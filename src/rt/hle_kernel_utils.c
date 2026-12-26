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

/* 0x00061e74 is the game's newlib FILE write callback used by the module-processing log
 * stream. It is a valid MIPS function entry (jr ra; move v0,zero), but lies in the four-byte
 * gap between codegen's f_00061e4c and f_00061e7c discoveries and therefore misses sr_lookup.
 * The actual callback ABI is write(cookie, buffer, byte_count). Treat the diagnostic stream as
 * a sink and report the complete byte count; returning zero makes __sfvwrite_r retry/stall.
 * sr_syscall applies the standard caller-saved/HI/LO DEADBEEF poison after this returns. */
static uint32_t h_ModuleStreamWrite(CpuState *s) {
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
    return s->r[6];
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
    char fmt_check[1024];
    if (!guest_cstr(A0, fmt_check, sizeof(fmt_check))) return -1;
    char line[1024];
    int written = sr_guest_format_host(s, A0, 5u, line, (int)sizeof(line));
    nk_guest_log("GAMELOG: %s\n", line);
    return written;
}
/* sceKernelPrintf returns 0 and not a length: PSP-measured (PSP-HLE-USER-MISC-001 misc-printf) for
 * "nk\n", for "%d %s\n" and for an empty text, from a user program with no debug console. */
static uint32_t h_KernelPrintf(CpuState *s) {
    return guest_printf_to_log(s) < 0 ? SCE_KERNEL_ERROR_ILLEGAL_ADDR : 0u;
}
/* The kernel's own printf returns the length here; no PSP was asked for this one. */
static uint32_t h_KernelStdioPrintf(CpuState *s) {
    const int written = guest_printf_to_log(s);
    return written < 0 ? SCE_KERNEL_ERROR_ILLEGAL_ADDR : (uint32_t)written;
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
    sr_hle_register(0xc2145e80u, "snprintf", h_SysclibSnprintf);
}

#ifndef SR_MPEG_MEDIA_SELFTEST
/* From sr_hle_init(). */
void hle_register_init_kernel_utils_1(void) {
    sr_hle_register(0x00061e74u, "newlibModuleStreamWrite", h_ModuleStreamWrite);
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
