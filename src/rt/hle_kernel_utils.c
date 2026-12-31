// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* Kernel utilities: memset, memcpy and strlen, the std handles, kernel printf, and GPI/GPO.
 * Extracted from hle.c on 2026-10-31 (#307). */

#include "hle_internal.h"

/* 0x00061e74 is the game's own print call for its module-processing log. It is a valid MIPS function
 * entry (jr ra; move v0,zero), but lies between codegen's f_00061e4c and f_00061e7c discoveries and
 * therefore misses sr_lookup. Checked against the title's own use of the call (#5000): the text
 * arrives in the first argument, NUL-terminated, and there is no other argument, so a1 and a2 hold
 * whatever the caller left there. Log the text and return zero, as the game's function does.
 * sr_syscall applies the standard caller-saved/HI/LO DEADBEEF poison after this returns. */
static uint32_t h_ModuleLogPrint(CpuState *s) {
    uint32_t buf = s->r[4];
    if (sr_inrange(buf)) {
        char temp[512];
        int i;
        for (i = 0; i < 511; i++) {
            if (!sr_inrange(buf + i)) break;
            char c = (char)MEM_R8(buf + i);
            if (c == '\0') { temp[i] = '\0'; break; }
            temp[i] = c;
        }
        temp[i] = '\0';
        nk_guest_log("MODULE_LOG: %s\n", temp);
        fflush(stderr);
    }
    return 0u;
}
static uint32_t h_Memset(CpuState *s) {
    /* a0=dst, a1=byte_val, a2=size */
    uint32_t dst = A0, val = A1 & 0xff, n = A2;
    /* A CPU fill: a span through a swizzled VRAM mirror lands where the
     * same scalar stores would (sr_guest_fill, #1049). */
    if (n && sr_guest_fill(dst, (uint8_t)val, n)) {
        if (g_sr_heap_watch) sr_heap_note_bulk_write(dst, n, 0u);
    } else if (n) {
        sr_oor(dst, val, 1);
    }
    return dst;
}
static uint32_t h_Strlen(CpuState *s) {
    (void)s;
    if (!A0) {
        sr_oor(A0, 0u, 0);
        return 0u;
    }
    uint32_t readable = sr_guest_span_prefix(A0, 0xFFFFFFFFu);
    if (!readable) {
        sr_oor(A0, 0u, 0);
        return 0u;
    }
    for (uint32_t i = 0; i < readable; i++) {
        if (sr_r8(A0 + i) == 0u) return i;
    }
    sr_oor(A0, 0u, 0);
    return 0u;
}
static uint32_t h_Memcpy(CpuState *s) {
    /* a0=dst, a1=src, a2=size */
    uint32_t dst = A0, src = A1, n = A2;
    /* A CPU copy with memmove semantics; spans through a swizzled VRAM
     * mirror are copied in measured-contiguous pieces (sr_guest_memmove, #1049). */
    if (n && sr_guest_memmove(dst, src, n)) {
        if (g_sr_heap_watch) sr_heap_note_bulk_write(dst, n, 0u);
    } else if (n) {
        sr_oor(dst, 0u, 1);
        sr_oor(src, 0u, 0);
    }
    return dst;
}
/* PSP-HLE-STDIO-001 (docs/HARDWARE_ORACLE.md, PSP-3000): the three imports return three
 * distinct kernel UIDs, none of them 1, the same three in both measured launch contexts (the
 * XMB and the game context, each launched through PSPLink). hle_internal.h holds the values and
 * what is unmeasured about them. Each names its reserved standard entry of the descriptor
 * table, which the sceIo* handlers reach through hle_io_guest_fd(). Returning a handle claims
 * nothing about a call made with it: a read from Stdin is unmeasured. */
static uint32_t h_KernelStdin(CpuState *s) { (void)s; return HLE_STD_HANDLE_STDIN; }
static uint32_t h_KernelStdout(CpuState *s) { (void)s; return HLE_STD_HANDLE_STDOUT; }
static uint32_t h_KernelStderr(CpuState *s) { (void)s; return HLE_STD_HANDLE_STDERR; }

/* sceKernelUtilsMt19937Init(ctx, seed) and sceKernelUtilsMt19937UInt(ctx): the MT19937 generator,
 * project-authored from Matsumoto and Nishimura, "Mersenne Twister" (ACM TOMACS 8(1), 1998), and the
 * initialization of their 2002 revision, which C++ std::mt19937 specifies too. The guest owns the
 * 2500-byte context (PSPSDK psputils.h SceKernelUtilsMt19937Context): the count, then 624 words.
 * MEASURED on a PSP-3000 (PSP-HLE-HPRM-002, 2026-12-23): the init returns 0 and leaves the count 0
 * and the words already advanced once, and each draw raises the count by 1. PSPAutotests
 * tests/hash/mt19937ctx.expected at 49ed32cd5890d3817d18d253fa7ea95b7faa8279 (recorded on a PSP) has
 * the same, and a draw changes the words: so a draw advances the word it hands out, not all 624 at
 * once. Which word changes, and the count after the 624th draw (0 here), are UNMEASURED; the numbers
 * are the same either way. */
#define MT19937_N 624u
#define MT19937_M 397u
#define MT19937_CTX_BYTES (4u + 4u * MT19937_N)

static uint32_t mt19937_advance(uint32_t word, uint32_t next, uint32_t middle) {
    const uint32_t y = (word & 0x80000000u) | (next & 0x7fffffffu);
    return middle ^ (y >> 1) ^ ((y & 1u) ? 0x9908b0dfu : 0u);
}

static uint32_t h_KernelUtilsMt19937Init(CpuState *s) {
    uint32_t mt[MT19937_N];
    /* No bad context was passed on the PSP: this refusal is UNMEASURED. */
    if (!A0 || !sr_guest_span_writable(A0, MT19937_CTX_BYTES)) {
        static int noted;
        if (!noted) {
            noted = 1;
            fprintf(stderr, "HLE: sceKernelUtilsMt19937Init refused a context that cannot be written, 0x%08x "
                            "(0x%08x, not PSP-measured)\n", A0, (unsigned)HLE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        return HLE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    mt[0] = A1;
    for (uint32_t i = 1; i < MT19937_N; i++) mt[i] = 1812433253u * (mt[i - 1u] ^ (mt[i - 1u] >> 30)) + i;
    for (uint32_t i = 0; i < MT19937_N; i++)
        mt[i] = mt19937_advance(mt[i], mt[(i + 1u) % MT19937_N], mt[(i + MT19937_M) % MT19937_N]);
    MEM_W32(A0, 0u);
    for (uint32_t i = 0; i < MT19937_N; i++) MEM_W32(A0 + 4u + 4u * i, mt[i]);
    return 0u;
}

static uint32_t h_KernelUtilsMt19937UInt(CpuState *s) {
    /* Every result is a random number, so a bad context has no error to return. */
    if (!A0 || !sr_guest_span_writable(A0, MT19937_CTX_BYTES))
        return hle_unmodelled_stop("sceKernelUtilsMt19937UInt", "with a context that cannot be written, 0x%08x", A0);
    /* The count is the guest's to overwrite: taken modulo 624, it never leaves the context. */
    const uint32_t i = MEM_R32(A0) % MT19937_N, words = A0 + 4u;
    uint32_t y = MEM_R32(words + 4u * i);
    MEM_W32(words + 4u * i, mt19937_advance(y, MEM_R32(words + 4u * ((i + 1u) % MT19937_N)),
                                            MEM_R32(words + 4u * ((i + MT19937_M) % MT19937_N))));
    MEM_W32(A0, (i + 1u) % MT19937_N);
    y ^= y >> 11;
    y ^= (y << 7) & 0x9d2c5680u;
    y ^= (y << 15) & 0xefc60000u;
    return y ^ (y >> 18);
}

/* Formats the variadic words ($5 onward) to the host log, which stands in for the PSP's debug
 * console. The length of the text, or -1 when the format is not readable, NUL-terminated guest
 * text; what a PSP answers for that is not measured. */
static int guest_printf_to_log(CpuState *s) {
    /* A text of any length is readable: a long one prints cut, and the run goes on. */
    uint32_t end = A0;
    do {
        if (!end || !sr_guest_span_readable(end, 1u)) return -1;
    } while (MEM_R8(end++));
    char line[1024];
    int written = sr_guest_format_host(s, A0, 5u, line, (int)sizeof(line));
    nk_guest_log("GAMELOG: %s\n", line);
    return written;
}
/* sceKernelPrintf returns 0 and not a length: PSP-measured (PSP-HLE-USER-MISC-001 misc-printf) for
 * "nk\n", for "%d %s\n" and for an empty text, from a user program with no debug console. */
static uint32_t h_KernelPrintf(CpuState *s) {
    return guest_printf_to_log(s) < 0 ? hle_note_error("sceKernelPrintf format", A0, SCE_KERNEL_ERROR_ILLEGAL_ADDR) : 0u;
}
/* The kernel's own printf returns the length here; no PSP was asked for this one. */
static uint32_t h_KernelStdioPrintf(CpuState *s) {
    const int written = guest_printf_to_log(s);
    if (written < 0) return hle_note_error("printf format", A0, SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    static int noted;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: printf (0xcab439df) returns the text length here. Its PSP result is unknown.\n");
    }
    return (uint32_t)written;
}

/* Positive-capacity termination and the full rendered count follow uOFW
 * f7b0623168842f02cddbdbf9437ac0c2380c51c8, src/kd/sysmem/sysclib.c
 * (prnt/snprintf_char), and PPSSPP cdf563b85c42c275ec2835a0883f48d63a9c9406,
 * Core/HLE/sceKernelInterrupt.cpp (sysclib_snprintf). Reference-derived, not
 * PSP-measured. Zero capacity is outside this model: uOFW's callback can
 * still write a terminator, so do not assume C99 zero-capacity behavior. */
static uint32_t h_SysclibSnprintf(CpuState *s) {
    uint32_t capacity = A1;
    if (!capacity)
        return hle_unmodelled_stop("SysclibForKernel_snprintf", "zero capacity");
    if (!A0 || !sr_guest_span_writable_any_view(A0, capacity))
        return hle_unmodelled_stop("SysclibForKernel_snprintf", "unwritable destination span");
    char fmt_check[1024];
    if (!guest_cstr(A2, fmt_check, sizeof(fmt_check)))
        return hle_unmodelled_stop("SysclibForKernel_snprintf", "unreadable or oversized format");

    /* Stage the result so rejected formats or arguments never write guest memory. */
    char result[SR_SYSCLIB_SNPRINTF_LIMIT + 1];
    int cap = (capacity < sizeof(result)) ? (int)capacity : (int)sizeof(result);
    int written = sr_guest_format_sysclib_snprintf(s, A2, result, cap);
    if (written < 0)
        return hle_unmodelled_stop("SysclibForKernel_snprintf",
                                   "unsupported format, argument or output length");
    uint32_t size = (written < cap) ? (uint32_t)written + 1u : (uint32_t)cap;
    if (!sr_guest_copy_out(A0, result, size))
        return hle_unmodelled_stop("SysclibForKernel_snprintf", "unwritable output span");
    if (g_sr_heap_watch) sr_heap_note_bulk_write(A0, size, 0u);
    static int noted;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: reference-derived, not PSP-measured: SysclibForKernel_snprintf\n");
    }
    return (uint32_t)written;
}

/* MD5 (RFC 1321) and SHA-1 (RFC 3174), one-shot and in blocks, project-authored from the two RFCs.
 * PSPAutotests tests/hash/{hash,md5ctx,sha1ctx}.expected (rev 49ed32cd, recorded on a PSP) fix what the
 * caller sees: the digests, BlockInit returning 0, and the 96-byte context the caller owns, which the
 * public PSPSDK header psputils.h names (SceKernelUtilsMd5Context, SceKernelUtilsSha1Context):
 *   words 0-3 or 0-4 are the chaining values, and MD5 leaves word 4 as it was;
 *   word 5 is the number of bytes waiting in the block buffer, words 6-7 the 64-bit byte total;
 *   byte 32 starts the 64-byte block buffer. MD5 copies whole blocks through it, SHA-1 does not.
 * All state is in the context, so a copied context finishes on its own and two can be interleaved.
 * The recordings print no result for the other calls; they return 0 here (the header documents a
 * negative value for an error). What BlockResult leaves in the context is not measured: it is
 * not written. A NULL or unmapped pointer, or a context whose waiting count is not below 64, is not
 * measured and stops the run by name. */
#define UTILS_HASH_CTX_BYTES 96u
#define UTILS_HASH_BLOCK 64u
typedef struct {
    uint32_t h[5];
    uint32_t fill;      /* bytes waiting in buf */
    uint64_t total;
    uint8_t buf[UTILS_HASH_BLOCK];
    int sha1;
} UtilsHash;

static uint32_t rotl32(uint32_t v, unsigned n) { return (v << n) | (v >> (32u - n)); }

static void md5_block(uint32_t h[5], const uint8_t *p) {
    /* RFC 1321 section 3.4: T[i] is the integer part of 4294967296 * abs(sin(i + 1)). */
    static const uint32_t t[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
    };
    static const uint8_t shift[4][4] = { { 7, 12, 17, 22 }, { 5, 9, 14, 20 }, { 4, 11, 16, 23 }, { 6, 10, 15, 21 } };
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    for (unsigned i = 0; i < 64u; i++) {
        uint32_t f;
        unsigned g;
        switch (i / 16u) {
            case 0u: f = (b & c) | (~b & d); g = i; break;
            case 1u: f = (b & d) | (c & ~d); g = (5u * i + 1u) % 16u; break;
            case 2u: f = b ^ c ^ d; g = (3u * i + 5u) % 16u; break;
            default: f = c ^ (b | ~d); g = (7u * i) % 16u; break;
        }
        const uint32_t x = (uint32_t)p[4u * g] | ((uint32_t)p[4u * g + 1u] << 8) |
                           ((uint32_t)p[4u * g + 2u] << 16) | ((uint32_t)p[4u * g + 3u] << 24);
        const uint32_t next = b + rotl32(a + f + x + t[i], shift[i / 16u][i % 4u]);
        a = d; d = c; c = b; b = next;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
}

static void sha1_block(uint32_t h[5], const uint8_t *p) {
    static const uint32_t k[4] = { 0x5a827999u, 0x6ed9eba1u, 0x8f1bbcdcu, 0xca62c1d6u };
    uint32_t w[80];
    for (unsigned i = 0; i < 16u; i++)
        w[i] = ((uint32_t)p[4u * i] << 24) | ((uint32_t)p[4u * i + 1u] << 16) |
               ((uint32_t)p[4u * i + 2u] << 8) | (uint32_t)p[4u * i + 3u];
    for (unsigned i = 16u; i < 80u; i++) w[i] = rotl32(w[i - 3u] ^ w[i - 8u] ^ w[i - 14u] ^ w[i - 16u], 1u);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (unsigned i = 0; i < 80u; i++) {
        const unsigned round = i / 20u;
        const uint32_t f = round == 0u ? ((b & c) | (~b & d)) :
                           round == 2u ? ((b & c) | (b & d) | (c & d)) : (b ^ c ^ d);
        const uint32_t next = rotl32(a, 5u) + f + e + w[i] + k[round];
        e = d; d = c; c = rotl32(b, 30u); b = a; a = next;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

static void utils_hash_init(UtilsHash *ctx, int sha1) {
    memset(ctx, 0, sizeof *ctx);
    ctx->h[0] = 0x67452301u; ctx->h[1] = 0xefcdab89u; ctx->h[2] = 0x98badcfeu; ctx->h[3] = 0x10325476u;
    ctx->h[4] = 0xc3d2e1f0u;
    ctx->sha1 = sha1;
}

static void utils_hash_bytes(UtilsHash *ctx, const uint8_t *data, uint32_t size) {
    ctx->total += size;
    while (size) {
        if (ctx->sha1 && ctx->fill == 0u && size >= UTILS_HASH_BLOCK) {
            sha1_block(ctx->h, data);
            data += UTILS_HASH_BLOCK; size -= UTILS_HASH_BLOCK;
            continue;
        }
        uint32_t take = UTILS_HASH_BLOCK - ctx->fill;
        if (take > size) take = size;
        memcpy(ctx->buf + ctx->fill, data, take);
        ctx->fill += take; data += take; size -= take;
        if (ctx->fill == UTILS_HASH_BLOCK) {
            if (ctx->sha1) sha1_block(ctx->h, ctx->buf);
            else md5_block(ctx->h, ctx->buf);
            ctx->fill = 0u;
        }
    }
}

static uint32_t utils_hash_finish(UtilsHash ctx, uint8_t digest[20]) {
    const uint64_t bits = ctx.total * 8u;
    const uint32_t words = ctx.sha1 ? 5u : 4u;
    uint8_t tail[UTILS_HASH_BLOCK + 8u] = { 0x80u };
    const uint32_t pad = (ctx.fill < 56u ? 56u : 120u) - ctx.fill;
    for (unsigned i = 0; i < 8u; i++) tail[pad + i] = (uint8_t)(bits >> (ctx.sha1 ? 56u - 8u * i : 8u * i));
    utils_hash_bytes(&ctx, tail, pad + 8u);
    for (uint32_t i = 0; i < words * 4u; i++)
        digest[i] = (uint8_t)(ctx.h[i / 4u] >> (ctx.sha1 ? 24u - 8u * (i % 4u) : 8u * (i % 4u)));
    return words * 4u;
}

/* The guest's data in host-sized pieces; the whole span is checked before the first is read. */
static int utils_hash_guest(UtilsHash *ctx, uint32_t data, uint32_t size) {
    if (size && (!data || !sr_guest_span_readable(data, size))) return 0;
    while (size) {
        uint8_t piece[256];
        const uint32_t n = size < sizeof piece ? size : (uint32_t)sizeof piece;
        for (uint32_t i = 0; i < n; i++) piece[i] = MEM_R8(data + i);
        utils_hash_bytes(ctx, piece, n);
        data += n; size -= n;
    }
    return 1;
}

static uint32_t utils_hash_result(const char *name, const UtilsHash *ctx, uint32_t out) {
    uint8_t digest[20];
    const uint32_t n = utils_hash_finish(*ctx, digest);
    if (!out || !sr_guest_span_writable(out, n))
        return hle_unmodelled_stop(name, "with an unwritable digest 0x%08x is not measured", out);
    for (uint32_t i = 0; i < n; i++) MEM_W8(out + i, digest[i]);
    return 0u;
}

static uint32_t utils_hash_digest(CpuState *s, const char *name, int sha1) {
    UtilsHash ctx;
    utils_hash_init(&ctx, sha1);
    if (!utils_hash_guest(&ctx, A0, A1))
        return hle_unmodelled_stop(name, "with unreadable data 0x%08x, size 0x%x, is not measured", A0, A1);
    return utils_hash_result(name, &ctx, A2);
}

static int utils_hash_load(uint32_t addr, int sha1, UtilsHash *ctx) {
    if (!addr || !sr_guest_span_writable(addr, UTILS_HASH_CTX_BYTES)) return 0;
    for (uint32_t i = 0; i < 5u; i++) ctx->h[i] = MEM_R32(addr + 4u * i);
    ctx->fill = MEM_R32(addr + 20u);
    ctx->total = (uint64_t)MEM_R32(addr + 24u) | ((uint64_t)MEM_R32(addr + 28u) << 32);
    for (uint32_t i = 0; i < UTILS_HASH_BLOCK; i++) ctx->buf[i] = MEM_R8(addr + 32u + i);
    ctx->sha1 = sha1;
    return ctx->fill < UTILS_HASH_BLOCK;
}

static void utils_hash_store_header(uint32_t addr, const UtilsHash *ctx) {
    for (uint32_t i = 0; i < (ctx->sha1 ? 5u : 4u); i++) MEM_W32(addr + 4u * i, ctx->h[i]);
    MEM_W32(addr + 20u, ctx->fill);
    MEM_W32(addr + 24u, (uint32_t)ctx->total);
    MEM_W32(addr + 28u, (uint32_t)(ctx->total >> 32));
}

static uint32_t utils_hash_block_init(CpuState *s, const char *name, int sha1) {
    UtilsHash ctx;
    if (!A0 || !sr_guest_span_writable(A0, UTILS_HASH_CTX_BYTES))
        return hle_unmodelled_stop(name, "with an unwritable context 0x%08x is not measured", A0);
    utils_hash_init(&ctx, sha1);
    utils_hash_store_header(A0, &ctx);
    return 0u;
}

static uint32_t utils_hash_block_update(CpuState *s, const char *name, int sha1) {
    UtilsHash ctx;
    if (!utils_hash_load(A0, sha1, &ctx))
        return hle_unmodelled_stop(name, "with a context 0x%08x that BlockInit did not fill is not measured", A0);
    if (!utils_hash_guest(&ctx, A1, A2))
        return hle_unmodelled_stop(name, "with unreadable data 0x%08x, size 0x%x, is not measured", A1, A2);
    utils_hash_store_header(A0, &ctx);
    for (uint32_t i = 0; i < UTILS_HASH_BLOCK; i++) MEM_W8(A0 + 32u + i, ctx.buf[i]);
    return 0u;
}

static uint32_t utils_hash_block_result(CpuState *s, const char *name, int sha1) {
    UtilsHash ctx;
    if (!utils_hash_load(A0, sha1, &ctx))
        return hle_unmodelled_stop(name, "with a context 0x%08x that BlockInit did not fill is not measured", A0);
    return utils_hash_result(name, &ctx, A1);
}

static uint32_t h_UtilsMd5Digest(CpuState *s) { return utils_hash_digest(s, "sceKernelUtilsMd5Digest", 0); }
static uint32_t h_UtilsMd5BlockInit(CpuState *s) { return utils_hash_block_init(s, "sceKernelUtilsMd5BlockInit", 0); }
static uint32_t h_UtilsMd5BlockUpdate(CpuState *s) { return utils_hash_block_update(s, "sceKernelUtilsMd5BlockUpdate", 0); }
static uint32_t h_UtilsMd5BlockResult(CpuState *s) { return utils_hash_block_result(s, "sceKernelUtilsMd5BlockResult", 0); }
static uint32_t h_UtilsSha1Digest(CpuState *s) { return utils_hash_digest(s, "sceKernelUtilsSha1Digest", 1); }
static uint32_t h_UtilsSha1BlockInit(CpuState *s) { return utils_hash_block_init(s, "sceKernelUtilsSha1BlockInit", 1); }
static uint32_t h_UtilsSha1BlockUpdate(CpuState *s) { return utils_hash_block_update(s, "sceKernelUtilsSha1BlockUpdate", 1); }
static uint32_t h_UtilsSha1BlockResult(CpuState *s) { return utils_hash_block_result(s, "sceKernelUtilsSha1BlockResult", 1); }

/* General-purpose I/O pins (TD-24 batch 4). sceKernelSetGPO stores the
 * output latch; sceKernelGetGPI reads the input pins, which are always 0 on
 * retail PSP (see the previous registration comment). The two are independent
 * hardware: storing a GPO value must never surface from GetGPI, and the
 * regression pins exactly that separation. Whether firmware validates or
 * masks the stored output bits is UNMEASURED: the value is retained
 * verbatim. */
static uint32_t s_gpo_latch = 0u;
static uint32_t s_gpi_pins = 0u;
static uint32_t h_SetGPO(CpuState *s) { s_gpo_latch = A0; return 0; }
static uint32_t h_GetGPI(CpuState *s) { (void)s; return s_gpi_pins; }
#ifdef SR_HLE_THREAD_SELFTEST
/* Test-build-only view of the retained GPO latch and synthetic GPI pins. Adds no production behaviour. */
uint32_t sr_hle_test_gpo_value(void) { return s_gpo_latch; }
void sr_hle_test_gpo_reset(void) { s_gpo_latch = 0u; }
uint32_t sr_hle_test_gpi_value(void) { return s_gpi_pins; }
void sr_hle_test_gpi_set(uint32_t val) { s_gpi_pins = val; }
void sr_hle_test_gpi_reset(void) { s_gpi_pins = 0u; }
#endif
void hle_register_gpi_gpo_handlers(void) {
    sr_hle_register(0x6ad345d7, "sceKernelSetGPO", h_SetGPO);
    /* GPI reads hardware general-purpose input pins; always 0 on retail PSP. */
    sr_hle_register(0x37fb5c42, "sceKernelGetGPI", h_GetGPI);
}

/* Registration runs of the shared helpers in hle.c (#307). Each holds one run of this file's
 * registrations, in their order, and is called from the helper where the run stood. */

/* From hle_register_bulk_memory_handlers(). */
void hle_register_bulk_memory_kernel_utils(void) {
    sr_hle_register(0xa089eca4, "sceKernelMemset", h_Memset);
    sr_hle_register(0x10f3bb61, "memset", h_Memset);
    sr_hle_register(0x52df196c, "strlen", h_Strlen);
    sr_hle_register(0x1839852a, "sceKernelMemcpy", h_Memcpy);
    sr_hle_register(0xc8186a58u, "sceKernelUtilsMd5Digest", h_UtilsMd5Digest);
    sr_hle_register(0x9e5c5086u, "sceKernelUtilsMd5BlockInit", h_UtilsMd5BlockInit);
    sr_hle_register(0x61e1e525u, "sceKernelUtilsMd5BlockUpdate", h_UtilsMd5BlockUpdate);
    sr_hle_register(0xb8d24e78u, "sceKernelUtilsMd5BlockResult", h_UtilsMd5BlockResult);
    sr_hle_register(0x840259f1u, "sceKernelUtilsSha1Digest", h_UtilsSha1Digest);
    sr_hle_register(0xf8fcd5bau, "sceKernelUtilsSha1BlockInit", h_UtilsSha1BlockInit);
    sr_hle_register(0x346f6da8u, "sceKernelUtilsSha1BlockUpdate", h_UtilsSha1BlockUpdate);
    sr_hle_register(0x585f1c09u, "sceKernelUtilsSha1BlockResult", h_UtilsSha1BlockResult);
    sr_hle_register(0xc2145e80u, "snprintf", h_SysclibSnprintf);
}

#ifndef SR_MPEG_MEDIA_SELFTEST
/* From sr_hle_init(). */
void hle_register_init_kernel_utils_1(void) {
    sr_hle_register(0x00061e74u, "moduleLogPrint", h_ModuleLogPrint);
}
#endif

#ifndef SR_MPEG_MEDIA_SELFTEST
/* From sr_hle_init(). */
void hle_register_init_kernel_utils_2(void) {
    sr_hle_register(0x13a5abef, "sceKernelPrintf", h_KernelPrintf);
    sr_hle_register(0xcab439df, "printf", h_KernelStdioPrintf);
    sr_hle_register(0xe860e75e, "sceKernelUtilsMt19937Init", h_KernelUtilsMt19937Init);
    sr_hle_register(0x06fb8a63, "sceKernelUtilsMt19937UInt", h_KernelUtilsMt19937UInt);
    hle_register_std_handle_handlers();
}
#endif

#ifndef SR_MPEG_MEDIA_SELFTEST
/* The std handles, shared by sr_hle_init() and the ThreadMan harness so the
 * PSP-HLE-STDIO-001 cells dispatch the production mapping. */
void hle_register_std_handle_handlers(void) {
    sr_hle_register(0x172d316e, "sceKernelStdin", h_KernelStdin);
    sr_hle_register(0xa6bab2e9, "sceKernelStdout", h_KernelStdout);
    sr_hle_register(0xf78ba90a, "sceKernelStderr", h_KernelStderr);
}
#endif
