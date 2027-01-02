// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors
//
/*
 * The codegen emits one C function per guest function with signature void f_<hexaddr>(CpuState*).
 * Those functions read and write this CpuState and access guest memory through the macros
 * below. Computed transfers go through dispatch(). When tracing is enabled (a trace file is
 * set), each translated instruction reports itself so the output can be diffed against the
 * PPSSPP reference trace (tools/TRACE_FORMAT.md).
 */

#ifndef PSP_RECOMP_RT_H
#define PSP_RECOMP_RT_H

#include <stdint.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fp_convert.h"
#ifdef __cplusplus
#include <atomic>
typedef std::atomic_int_least32_t atomic_int_least32_t;
#else
#include <stdatomic.h>
#endif

/* Debug framework — included early so sr_w32() can call sr_check_mem_watch(). */
#include "debug.h"
#include "flight_recorder.h"
#include "perf.h"
#include "stale_code.h"  /* TD-27 opt-in stale translated-code detector (declarations only) */

/* The CpuState layout version (issue #812: v3). Generated code refuses to compile against
 * another version (tools/codegen.py emits the guard), tools/mem_debug.py reads the same
 * number, and flight_recorder.c stamps it into every bundle's runtime block, where
 * assets/flight_recorder_schema.json pins it as a const and tools/flight_diff.py treats it
 * as a comparability condition. Bump it here and in the schema together. */
#ifndef SR_CPUSTATE_ABI_VERSION
#define SR_CPUSTATE_ABI_VERSION 3u
#endif

typedef struct CpuState {
    uint32_t r[32];     /* r[0] reads 0; the codegen never emits a write to r[0]. */
    uint32_t hi, lo;
    /* AOT code does NOT update this per instruction: sr_begin_impl() records the pc into
     * its own static trace slot, never into this field. Outside the guest interpreter this
     * therefore remains the last preemption/dispatch point and can be an entire call tree
     * away from a fault. The production guest interpreter is the explicit exception: while
     * it owns execution, it advances this field as the architectural PC and leaves the AOT
     * handoff destination here. Diagnostics must distinguish those two execution modes.
     * For the exact call site of the jal/jalr currently executing, use `r[31] - 8`: the
     * generated code assigns ra = call+8 at the call instruction itself. (The reference
     * interpreter in src/ref/cpu.h is different -- there pc IS exact.) */
    uint32_t pc;
    union {
        float f[32];
        uint32_t fi[32];
    };
    uint32_t fcr31;
    uint32_t fpcond;    /* FP compare result, separate from fcr31 to match PPSSPP */
    union {
        float v[128];   /* VFPU register file; physical order matches PPSSPP's v[128] */
        uint32_t vi[128];
    };
    uint32_t vfpuCtrl[16];  /* VFPU control: prefixes (S/T/D), cc, etc. */
    uint32_t cop0[32];      /* COP0 register bank; status is cop0[SR_CP0_STATUS] */
    uint32_t next_pc;       /* Branch/delay-slot bookkeeping for reference parity */
    uint32_t in_delay_slot;  /* Parity with ref::CpuState */
    uint32_t flow_kind;      /* Runtime transfer metadata, not architectural state */
    uint32_t flow_target;    /* Runtime transfer metadata, not architectural state */
    /* MIPS32 LLbit: 1 after `ll`, read by `sc`. Architectural, per thread. Cleared
     * only through sr_cpu_link_clear() at the events that end an atomic window:
     * exception return (eret), interrupt/callback return, HLE syscall return and
     * thread switch-in. Nothing else writes it, so an ll..sc window that crosses
     * none of those events always succeeds (ABI v3). */
    uint32_t llbit;
} CpuState;

#define SR_CP0_STATUS 12u

static inline uint32_t *sr_cp0_status_ptr(CpuState *s) {
    return &s->cop0[SR_CP0_STATUS];
}

/* End the current ll..sc atomic window: the next `sc` fails and stores nothing.
 * Called at every point where this runtime models an event the MIPS32 contract
 * says breaks the link (an exception return, an interrupt or callback returning
 * to the interrupted context, an HLE syscall returning, and a thread being
 * switched in). See docs/ARCHITECTURE.md "LL/SC link state". */
static inline void sr_cpu_link_clear(CpuState *s) {
    s->llbit = 0u;
}

/* VFPU control state of a new thread: identity S/T prefixes, no D prefix, and the
 * random-unit registers RCX0-7 (controls 8-15). The RCX words were measured on a
 * PSP-3000 with mfvc at thread entry, before any vrnds (2026-10-24, issue #326):
 * RCX0-3 = 3f800001 3f800002 3f800004 3f800008, RCX4-7 = 3f800000. The measurement
 * cannot tell thread creation from reset, so every thread-entry seed site calls
 * this, through sr_thread_ctrl_init. Controls 3-7 (CC and the rest) keep whatever the caller left. */
static inline void sr_vfpu_thread_ctrl_init(CpuState *s) {
    s->vfpuCtrl[0] = 0xe4u;
    s->vfpuCtrl[1] = 0xe4u;
    s->vfpuCtrl[2] = 0u;
    for (int i = 0; i < 4; i++) {
        s->vfpuCtrl[8 + i] = 0x3f800000u | (1u << i);
        s->vfpuCtrl[12 + i] = 0x3f800000u;
    }
}

/* FPU and VFPU control state of a new thread. FCR31 holds the enable bits of invalid operation,
 * division by zero and overflow (SR_FCR31_THREAD_ENTRY); the runtime raises no FPU exception, so
 * they only show in what the guest reads. */
static inline void sr_thread_ctrl_init(CpuState *s) {
    s->fcr31 = SR_FCR31_THREAD_ENTRY;
    sr_vfpu_thread_ctrl_init(s);
}

/* One step of the VFPU random unit, as one vrndi.s draw takes it (issue #326). The
 * rule is the PSP-3000 measurement in docs/HARDWARE_ORACLE.md (PSP-HLE-ISSUES-001,
 * 2026-10-24): state Ck = (RCX(k+4) & 0xffff) << 16 | (RCXk & 0xffff) for k = 0..3
 * and a carry c whose nibble k sits in bits 16-19 of RCXk; then C0' = 69069 C0 + 1,
 * C1' = xorshift32(C1; 13, 17, 5), C2' = C3, C3' = 2 C3 + C2 + c (mod 2^32),
 * c' = ((C2 >> 2) + (C3 >> 3) + (c >> 2)) >> 30, and the drawn word is
 * C0' + C1' + C3'. It reproduces all 1792 measured rows (the drawn word and RCX0-7
 * after the step). The new state goes back in the same layout. Bits 20-31 are not part
 * of the state and are left as found: they read 0x3f8 at thread entry, and mtvc stores
 * 0x3f8 there whatever was written (pspautotests e37443a6 tests/cpu/vfpu/vrnd.expected,
 * recorded on a PSP), so no guest write reaches another value.
 * The generated code and sr_vfpu_interp both call this. */
static inline uint32_t sr_vfpu_rnd_step(uint32_t rcx[8]) {
    uint32_t c[4], carry = 0u;
    for (int k = 0; k < 4; k++)
        c[k] = ((rcx[k + 4] & 0xffffu) << 16) | (rcx[k] & 0xffffu);
    for (int k = 0; k < 8; k++)
        carry |= ((rcx[k] >> 16) & 0xfu) << (4 * k);
    uint32_t x = c[1];
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    /* Each addend is below 2^30, so the 32-bit sum cannot wrap. */
    const uint32_t next_carry = ((c[2] >> 2) + (c[3] >> 3) + (carry >> 2)) >> 30;
    const uint32_t n[4] = {69069u * c[0] + 1u, x, c[3], 2u * c[3] + c[2] + carry};
    for (int k = 0; k < 4; k++) {
        rcx[k] = (rcx[k] & 0xfff00000u) | (((next_carry >> (4 * k)) & 0xfu) << 16) |
                 (n[k] & 0xffffu);
        rcx[k + 4] = (rcx[k + 4] & 0xfff00000u) |
                     (((next_carry >> (4 * (k + 4))) & 0xfu) << 16) | (n[k] >> 16);
    }
    return n[0] + n[1] + n[3];
}

/* VFPU forms measured on a PSP-3000 by PSP-VFPU-FORMS-001 (2026-10-28, issue #326;
 * docs/HARDWARE_ORACLE.md): the raw result words of vh2f, vuc2i, vsocp, vwbn and
 * vrndf1/vrndf2 under identity S/T/D prefixes, which is all these helpers model. The
 * generated code and sr_vfpu_interp both call them; a pending prefix and the widths no
 * cell covered fail closed in both lanes. */

/* vrndf1.s / vrndf2.s: one step of the random unit (sr_vfpu_rnd_step, the same state
 * update as vrndi.s) whose low 23 bits become the mantissa of a float in [1, 2)
 * (vrndf1) or [2, 4) (vrndf2). All 68 measured draws match. */
static inline uint32_t sr_vfpu_rndf_step(uint32_t rcx[8], int two) {
    return (two ? 0x40000000u : 0x3f800000u) | (sr_vfpu_rnd_step(rcx) & 0x7fffffu);
}

/* vh2f: one IEEE half to a float32 word. A half denormal becomes a zero of its sign;
 * exponent 31 keeps the 10-bit payload in the LOW mantissa bits (0x7c01 -> 0x7f800001,
 * 0x7e00 -> 0x7f800200), so infinities map to infinities; normals convert exactly.
 * vfim.s uses the same mapping for its immediate. The raw words are pinned in pspautotests
 * e37443a6 tests/cpu/vfpu/vfim.expected. PSP-VFPU-PREFIX-001 records the D-prefix behavior
 * applied after conversion. */
static inline uint32_t sr_vfpu_h2f(uint32_t h) {
    const uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 0x1fu, m = h & 0x3ffu;
    if (e == 0u) return sign;
    if (e == 31u) return sign | 0x7f800000u | m;
    return sign | ((e + 112u) << 23) | (m << 13);
}

/* PSP-VFPU-FORMS2-001 (PSP-3000, 2026-10-29, issue #326), identity prefixes unless a
 * helper says otherwise. */

/* vrnds.s: the seed word becomes all four 32-bit components of the random unit and its
 * 32-bit carry, whatever the state was (96 cells from two different states). The RCX
 * image is the one sr_vfpu_rnd_step reads and writes. */
static inline void sr_vfpu_rnd_seed(uint32_t rcx[8], uint32_t seed) {
    for (int k = 0; k < 8; k++)
        rcx[k] = (rcx[k] & 0xfff00000u) | (((seed >> (4 * k)) & 0xfu) << 16) |
                 ((k < 4 ? seed : seed >> 16) & 0xffffu);
}

/* vf2h: one float32 word to an IEEE half by truncation (round toward zero). A result
 * below the half normal range, a float denormal included, is a zero of its sign; an
 * exponent past the half range is an infinity of its sign; a NaN keeps its sign and the
 * LOW 10 mantissa bits, so 0x7fc00000 becomes 0x7c00 (vh2f's mapping run backwards). */
static inline uint32_t sr_vfpu_f2h(uint32_t b) {
    const uint32_t sign = (b >> 16) & 0x8000u, e = (b >> 23) & 0xffu, m = b & 0x7fffffu;
    if (e == 0xffu) return sign | 0x7c00u | (m & 0x3ffu);
    const int he = (int)e - 112;
    if (he >= 31) return sign | 0x7c00u;
    if (he <= 0) return sign;
    return sign | ((uint32_t)he << 10) | (m >> 13);
}

/* vc2i: one byte b to the top byte of a word, the rest zero. */
static inline uint32_t sr_vfpu_c2i(uint32_t b) {
    return (b & 0xffu) << 24;
}

/* vuc2i: one byte b to the word (b * 0x01010101) >> 1. */
static inline uint32_t sr_vfpu_uc2i(uint32_t b) {
    return ((b & 0xffu) * 0x01010101u) >> 1;
}

/* vus2i: one unsigned 16-bit half h to the word h << 15 (zero-extended, not the vuc2i
 * replicate); vs2i's twin is h << 16. Unrecorded PSP read (PSP-3000, 2026-11-08, issue #326,
 * probe case vfpu-vus2i): 0x0000ffff -> 0x7fff8000, 0x8000 -> 0x40000000 and
 * 0x12345678 -> 0x2b3c0000 (low half) and 0x091a0000 (high half). */
static inline uint32_t sr_vfpu_us2i(uint32_t h) {
    return (h & 0xffffu) << 15;
}

/* vwbn.s with exponent imm8 e: a word whose exponent field is 0xff passes unchanged.
 * Otherwise the significand (implicit bit included for a normal, the raw mantissa for a
 * zero or denormal) shifts left by (x_exp - e) & 15 when x_exp > e, right by
 * (e - x_exp) & 15 when 0 < x_exp < e, not at all otherwise, and the low 23 bits become
 * the mantissa of a float with the operand's sign and exponent e. The 4-bit shift count
 * is what the cells show: 1e10 at e = 0x7f shifts by 1, the largest normal by 15, the
 * smallest normal right by 14. All 448 measured words (eight exponents) match. */
static inline uint32_t sr_vfpu_wbn(uint32_t x, uint32_t e) {
    const uint32_t xe = (x >> 23) & 0xffu;
    if (xe == 0xffu) return x;
    uint32_t sig = (x & 0x7fffffu) | (xe != 0u ? 0x800000u : 0u);
    if (xe > e) sig <<= (xe - e) & 15u;
    else if (xe != 0u && xe < e) sig >>= (e - xe) & 15u;
    return (x & 0x80000000u) | ((e & 0xffu) << 23) | (sig & 0x7fffffu);
}

/* vsbn.s: x with its exponent field set to (127 + t) & 0xff, t the raw integer word of the
 * second source, sign and mantissa kept; a word whose exponent field is 0 or 0xff passes
 * unchanged. pspautotests e37443a6 tests/cpu/vfpu/vector.expected (recorded on a PSP): all 152
 * checkVsbn words, 19 sources against t = 0, 8, 16, 32, -127, -128, 128 and 129, so 1.0 with
 * t = -127 gives 0x00000000, with t = 128 gives 0x7f800000, and 1e-20 with t = 129 gives
 * 0x003ce508. The pass-through cells are the zeros and infinities; no denormal or NaN source
 * was recorded, and they take the same exponent-field test. */
static inline uint32_t sr_vfpu_sbn(uint32_t x, uint32_t t) {
    const uint32_t xe = (x >> 23) & 0xffu;
    if (xe == 0u || xe == 0xffu) return x;
    return (x & 0x807fffffu) | (((127u + t) & 0xffu) << 23);
}

/* vsocp: one operand x to the pair (sat0(1 - x), sat0(x)), sat0 clamping to [0, 1]
 * with +0 for anything at or below zero. A denormal operand counts as a zero of its
 * sign; a NaN operand writes the canonical 0x7f800001 to both lanes. */
static inline void sr_vfpu_socp(uint32_t x, uint32_t out[2]) {
    if ((x & 0x7f800000u) == 0u) x &= 0x80000000u;
    if ((x & 0x7fffffffu) > 0x7f800000u) {
        out[0] = out[1] = 0x7f800001u;
        return;
    }
    float f, a;
    memcpy(&f, &x, 4);
    a = 1.0f - f;
    a = a <= 0.0f ? 0.0f : (a > 1.0f ? 1.0f : a);
    f = f <= 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
    memcpy(&out[0], &a, 4);
    memcpy(&out[1], &f, 4);
}

/* LLE Phase 1 (PR 2): COP0/exception/eret helpers and flow metadata. Included
 * here so generated code and the interpreter share one declaration site. */
#include "cpu_lle.h"

/* LLE Phase 1 (PR 3): per-domain HLE/LLE selection and the import-call seam.
 * Included here so generated import stubs share one declaration site. The
 * header only forward-declares struct CpuState, so include order is free. */
#include "domain_mode.h"

#ifndef __cplusplus
_Static_assert(SR_CPUSTATE_ABI_VERSION == 3u, "unsupported CpuState ABI version");
_Static_assert(offsetof(CpuState, cop0) == 852u, "CpuState cop0 offset drift");
_Static_assert(offsetof(CpuState, next_pc) == 980u, "CpuState next_pc offset drift");
_Static_assert(offsetof(CpuState, in_delay_slot) == 984u,
               "CpuState in_delay_slot offset drift");
_Static_assert(offsetof(CpuState, flow_kind) == 988u, "CpuState flow_kind offset drift");
_Static_assert(offsetof(CpuState, flow_target) == 992u,
               "CpuState flow_target offset drift");
_Static_assert(offsetof(CpuState, llbit) == 996u, "CpuState llbit offset drift");
_Static_assert(sizeof(CpuState) == 1000u, "CpuState size drift");
#endif

/* Guest memory: a single host region. g_mem points at guest 0x08000000, and the underlying
 * allocation also extends 0x04000000 bytes *below* g_mem so the same arena covers VRAM/eDRAM
 * (0x04000000..0x041fffff). SR_HOST maps a VRAM address to g_mem minus an offset that still
 * lands inside the allocation. Keeping SR_RAM_BASE at 0x08000000 means the recompiled code's
 * MEM_* macros are unchanged (no rebuild of the big object). */
extern uint8_t *g_mem;
/* The driver binds this once before a VSH session. Games leave it unset. */
typedef enum SrVshModel {
    SR_VSH_NONE = 0,
    SR_VSH_PSP_1000 = 1000,
    SR_VSH_PSP_2000 = 2000
} SrVshModel;
extern SrVshModel sr_vsh_model;
#define SR_RAM_BASE 0x08000000u
/* Ordinary games keep their 32 MiB partition and the existing 64 MiB backing. */
#ifndef SR_GAME_RAM_MIB
#define SR_GAME_RAM_MIB 32
#endif
#if SR_GAME_RAM_MIB != 32 && SR_GAME_RAM_MIB != 64 && SR_GAME_RAM_MIB != 76
#error "Unsupported game RAM size"
#elif defined(SR_LITE_COMPACT_MEMORY) && SR_GAME_RAM_MIB != 32
#error "Lite supports 32 MiB only"
#endif
#define SR_USER_RAM_END (SR_RAM_BASE + (SR_GAME_RAM_MIB * 0x100000u))
#define SR_PHYS(a)  ((a) & 0x1FFFFFFFu)
#define SR_VRAM_CPU_BASE 0x04000000u
#define SR_VRAM_CPU_END  0x04800000u
#define SR_VRAM_CPU_MASK 0xFF800000u
#ifdef SR_LITE_COMPACT_MEMORY
#ifdef SR_VERIFY
#error "SR_VERIFY requires the flat guest arena"
#endif
#define SR_GUEST_RAM_SIZE    0x02000000u
#define SR_LITE_VRAM_SIZE    0x00200000u
#define SR_LITE_SCRATCH_BASE 0x00010000u
#define SR_LITE_SCRATCH_SIZE 0x00004000u
#ifndef SR_LITE_FLAT_IMAGE_BYTES
#define SR_LITE_FLAT_IMAGE_BYTES 0u
#endif

/* A guest span may cross CPU VRAM views, but never a gap between windows. */
static inline uint32_t sr_lite_window_remaining(uint32_t address) {
    uint32_t phys = SR_PHYS(address);
    if (phys - SR_RAM_BASE < SR_GUEST_RAM_SIZE)
        return SR_RAM_BASE + SR_GUEST_RAM_SIZE - phys;
    if (phys >= SR_VRAM_CPU_BASE && phys < SR_VRAM_CPU_END)
        return SR_VRAM_CPU_END - phys;
#if SR_LITE_FLAT_IMAGE_BYTES > 0
    if (phys < SR_LITE_FLAT_IMAGE_BYTES)
        return SR_LITE_FLAT_IMAGE_BYTES - phys;
#endif
    if (phys - SR_LITE_SCRATCH_BASE < SR_LITE_SCRATCH_SIZE)
        return SR_LITE_SCRATCH_BASE + SR_LITE_SCRATCH_SIZE - phys;
    return 0u;
}
#else
#define SR_GUEST_RAM_SIZE (SR_GAME_RAM_MIB == 76 ? 0x04c00000u : 0x04000000u)
#endif
#define SR_GUEST_RAM_END (SR_RAM_BASE + SR_GUEST_RAM_SIZE)

/* CPU addresses in the 2 MiB VRAM mirror window share the same physical eDRAM.
 * The 0x042 and 0x046 views are swizzled; scalar accesses can translate each byte,
 * while a C host pointer cannot represent spans that cross a swizzle boundary. */
static inline int sr_vram_cpu_aperture(uint32_t address) {
    return (SR_PHYS(address) & SR_VRAM_CPU_MASK) == SR_VRAM_CPU_BASE;
}

static inline int sr_vram_cpu_span_touches(uint32_t address, uint32_t width) {
    if (width == 0u) return 0;
    uint32_t first = SR_PHYS(address);
    uint32_t last = SR_PHYS(address + width - 1u);
    return first < SR_VRAM_CPU_END && last >= SR_VRAM_CPU_BASE;
}

static inline uint32_t sr_vram_cpu_address(uint32_t address) {
    uint32_t phys = SR_PHYS(address);
    if (!sr_vram_cpu_aperture(address)) return phys;

    uint32_t mirror = (phys >> 21) & 3u;
    uint32_t offset = phys & 0x001FFFFFu;
    if (mirror == 1u) {
        offset ^= 0x2040u;
    } else if (mirror == 3u) {
        uint32_t bank = (offset >> 5) & 0x1Fu;
        bank = ((bank << 1) | (bank >> 4)) & 0x1Fu;
        offset = (offset & ~0x3E0u) | (bank << 5);
        offset ^= 0x2040u;
    }
    return SR_VRAM_CPU_BASE + offset;
}

static inline int sr_guest_span_hits_swizzled_vram_mirror(uint32_t address,
                                                           uint32_t size) {
    if (size == 0u) return 0;
    uint64_t first = SR_PHYS(address);
    uint64_t end = first + (uint64_t)size;
    int intersects = (first < 0x04400000ull && end > 0x04200000ull) ||
                     (first < 0x04800000ull && end > 0x04600000ull);
    if (!intersects) return 0;
    uint64_t last = end - 1u;
    if (first < 0x04200000ull || last >= 0x04800000ull ||
        ((first >> 21) & 3u) != ((last >> 21) & 3u)) return 1;
    uint32_t region = (uint32_t)((first >> 21) & 3u);
    uint32_t first_offset = (uint32_t)first & 0x001FFFFFu;
    uint32_t last_offset = (uint32_t)last & 0x001FFFFFu;
    if (region == 1u)
        return (first_offset >> 6) != (last_offset >> 6) ||
               (first_offset >> 13) != (last_offset >> 13);
    if (region == 3u) return (first_offset >> 5) != (last_offset >> 5);
    return 1;
}

/* `caller` names the function that asked for the refused span (the span
 * predicates below pass their caller's __func__), so a log line identifies the
 * bulk path that still forms one host pointer over a swizzled mirror. */
static inline void sr_guest_span_report_vram_mirror_boundary(const char *caller) {
    static int reported;
    if (!reported) {
        reported = 1;
        fprintf(stderr,
                "SEMANTIC_BOUNDARY: VRAM_MIRROR_BULK_UNSUPPORTED; bulk access through "
                "a swizzled VRAM mirror is not supported yet (caller: %s).\n",
                caller ? caller : "unknown");
    }
}

/* Signed offset so addresses below SR_RAM_BASE map below g_mem.
 * With SR_RAM_BASE=0x08000000, RAM starts at g_mem and VRAM/eDRAM at 0x04000000 is at g_mem - 0x04000000. */
static inline uint8_t *sr_host_address(uint32_t address) {
#ifdef SR_LITE_COMPACT_MEMORY
    uint32_t phys = SR_PHYS(address);
    if (phys - SR_RAM_BASE < SR_GUEST_RAM_SIZE)
        return g_mem + (phys - SR_RAM_BASE);
    if (sr_vram_cpu_aperture(phys))
        return g_mem + SR_GUEST_RAM_SIZE + (sr_vram_cpu_address(phys) - SR_VRAM_CPU_BASE);
#if SR_LITE_FLAT_IMAGE_BYTES > 0
    /* The low flat image uses the same address for its scratch intersection as
     * the full arena does. The layout generator never splits the scratchpad. */
    if (phys < SR_LITE_FLAT_IMAGE_BYTES)
        return g_mem + SR_GUEST_RAM_SIZE + SR_LITE_VRAM_SIZE + SR_LITE_SCRATCH_SIZE + phys;
#endif
    if (phys - SR_LITE_SCRATCH_BASE < SR_LITE_SCRATCH_SIZE)
        return g_mem + SR_GUEST_RAM_SIZE + SR_LITE_VRAM_SIZE + (phys - SR_LITE_SCRATCH_BASE);
    fprintf(stderr, "LITE_GUEST_ADDRESS_OUT_OF_RANGE addr=0x%08" PRIx32 "\n", address);
    exit(EXIT_FAILURE);
#else
    return g_mem + (int32_t)(sr_vram_cpu_address(address) - SR_RAM_BASE);
#endif
}
#define SR_HOST(a)  sr_host_address((uint32_t)(a))
/* Scalar accessors use this only after proving a normal-RAM/non-mirror span, keeping
 * the common path to one VRAM-range test rather than repeating alias translation. */
#ifdef SR_LITE_COMPACT_MEMORY
#define SR_HOST_LINEAR(a) SR_HOST(a)
#else
#define SR_HOST_LINEAR(a) (g_mem + (int32_t)(SR_PHYS(a) - SR_RAM_BASE))
#endif

/* The flat arena covers guest physical [0, SR_GUEST_RAM_END). */
static inline int sr_inrange(uint32_t a) {
#ifdef SR_LITE_COMPACT_MEMORY
    return sr_lite_window_remaining(a) != 0u;
#else
    return (uint32_t)SR_PHYS(a) < SR_GUEST_RAM_END;
#endif
}
/* Width-aware variant for multi-byte accesses. sr_inrange(a) alone only checks the
 * FIRST byte, so e.g. a 4-byte read starting at phys 0x0bfffffe would pass it while
 * its last byte lands past the arena's actual end (past the calloc'd allocation).
 * Used by the r16/r32/w16/w32 accessors below; sr_inrange(a) (width 1) is unchanged
 * for sr_r8/sr_w8_pc and the arena/texture-bounds checks elsewhere in the runtime. */
static inline int sr_inrange_n(uint32_t a, uint32_t width) {
#ifdef SR_LITE_COMPACT_MEMORY
    uint32_t remaining = sr_lite_window_remaining(a);
    return remaining != 0u && width <= remaining;
#else
    uint32_t phys = (uint32_t)SR_PHYS(a);
    return phys < SR_GUEST_RAM_END && (SR_GUEST_RAM_END - phys) >= width;
#endif
}
extern volatile int g_sr_vram_read_pending;
void sr_ge_vram_read_prepare(uint32_t physical_addr, uint32_t width);
void sr_ge_vram_write_prepare(uint32_t physical_addr, uint32_t width);
void sr_ge_vram_write_commit(uint32_t physical_addr, uint32_t width);
/* Standalone CPU tests link just the checked accessors, without ge.c. */
int sr_ge_vram_store_word(uint32_t addr, uint32_t value) __attribute__((weak));
/* Watch CPU stores in the visible rows of one validated GPU scanout.
 * first/end are canonical VRAM addresses, end exclusive. Zero disables it.
 * Rearming after an accepted present clears the previous write indication. */
void ge_watch_cpu_scanout(uint32_t first, uint32_t end, uint32_t pitch, uint32_t visible_row);
int ge_scanout_written(void);
static inline void sr_guest_vram_read_prepare_bytes(uint32_t addr, uint32_t width);

/* --- Guest-memory span validation (issue #15) --------------------------------
 * Overflow-safe bounds checks for BULK / string / parser accesses, where a whole
 * [addr, addr+size) range is touched at once (a memcpy, a string walk, a parsed
 * record) rather than one scalar. The scalar accessors already use sr_inrange_n();
 * these give bulk boundaries the same overflow-safe guarantee under an
 * intent-revealing name. Routing existing HLE/parser call sites through them is
 * tracked by #15; the checks themselves are proven by tests/native/guestmem_selftest.c.
 *
 * A zero-size span is always valid (it touches no bytes, so the base need not be
 * in range). readable/writable are identical today because the guest arena is one
 * uniformly read/write region; they are kept distinct so a call site states intent
 * and a future read-only region only changes one of them. */
static inline int sr_guest_span_readable_at(uint32_t addr, uint32_t size,
                                            const char *caller) {
    if (size == 0u) return 1;
    if (!sr_inrange_n(addr, size)) return 0;
    if (sr_guest_span_hits_swizzled_vram_mirror(addr, size)) {
        sr_guest_span_report_vram_mirror_boundary(caller);
        return 0;
    }
    return 1;
}
static inline int sr_guest_span_writable_at(uint32_t addr, uint32_t size,
                                            const char *caller) {
    if (size == 0u) return 1;
    if (!sr_inrange_n(addr, size)) return 0;
    if (sr_guest_span_hits_swizzled_vram_mirror(addr, size)) {
        sr_guest_span_report_vram_mirror_boundary(caller);
        return 0;
    }
    return 1;
}

/* Range-checked destination test for writers that copy through sr_guest_copy_out()
 * or sr_guest_fill() instead of forming one host pointer over the span (#1049).
 * Unlike sr_guest_span_writable() it accepts a span through the swizzled VRAM
 * mirrors: those helpers walk the span in sr_guest_host_run() pieces, each inside
 * one block that stays contiguous in physical VRAM, and translate every piece
 * through SR_HOST(). A span that starts in one VRAM view and ends in another is
 * therefore exact as well: the bytes are guest-contiguous, and each lands where a
 * scalar store to that guest address would. Only a span that leaves the arena is
 * refused. Callers that still form a host pointer keep using
 * sr_guest_span_writable() and its VRAM_MIRROR_BULK_UNSUPPORTED report. */
static inline int sr_guest_span_writable_any_view(uint32_t addr, uint32_t size) {
    return size == 0u || sr_inrange_n(addr, size);
}

/* Bulk readers call this immediately before forming their host pointer. */
static inline int sr_guest_span_readable_current_at(uint32_t addr, uint32_t size,
                                                    const char *caller) {
    if (!sr_guest_span_readable_at(addr, size, caller)) return 0;
    if (__builtin_expect(g_sr_vram_read_pending, 0) &&
        sr_vram_cpu_span_touches(addr, size))
        sr_ge_vram_read_prepare(sr_vram_cpu_address(addr), size);
    return 1;
}

/* Call sites keep the short names; the boundary report names the calling function. */
#define sr_guest_span_readable(addr, size) \
    sr_guest_span_readable_at((addr), (size), __func__)
#define sr_guest_span_writable(addr, size) \
    sr_guest_span_writable_at((addr), (size), __func__)
#define sr_guest_span_readable_current(addr, size) \
    sr_guest_span_readable_current_at((addr), (size), __func__)

/* Return the largest prefix of [addr, addr + size) that remains inside the
 * flat guest arena.  This is intentionally a prefix calculation, not a
 * validity predicate: a caller compares the prefix with the size it needs (the
 * DMAC path refuses any span whose prefix is short) or bounds a scan with it.
 * Callers must apply their own policy to an overrun before forming a host
 * pointer. */
static inline uint32_t sr_guest_span_prefix(uint32_t addr, uint32_t size) {
    if (size == 0u) return 0u;
#ifdef SR_LITE_COMPACT_MEMORY
    const uint32_t available = sr_lite_window_remaining(addr);
#else
    const uint32_t phys = (uint32_t)SR_PHYS(addr);
    if (phys >= SR_GUEST_RAM_END) return 0u;
    const uint32_t available = SR_GUEST_RAM_END - phys;
#endif
    return available < size ? available : size;
}

/* Checked size arithmetic for computing a span extent BEFORE validating it, so a
 * parser cannot wrap uint32_t (e.g. count*stride, base+len) into a small value that
 * then passes a bounds check. Return 1 and store the result on success; return 0 on
 * overflow and leave *out unmodified. `out` may be NULL to test only for overflow. */
static inline int sr_size_add_ok(uint32_t a, uint32_t b, uint32_t *out) {
    if (a > 0xFFFFFFFFu - b) return 0;
    if (out) *out = a + b;
    return 1;
}
static inline int sr_size_mul_ok(uint32_t a, uint32_t b, uint32_t *out) {
    if (a != 0u && b > 0xFFFFFFFFu / a) return 0;
    if (out) *out = a * b;
    return 1;
}

/* A checked pitched rectangle, expressed in bytes after resolving its pixel-space
 * origin.  `first` is the first byte touched and `total_bytes` is the bounding span:
 * (rows - 1) * row_pitch + row_bytes.  Rows may overlap (row_pitch < row_bytes);
 * framebuffer callers that forbid that shape must enforce their semantic constraint
 * before asking for the memory span. */
typedef struct SrGuestRectSpan {
    uint32_t first;
    uint32_t row_pitch;
    uint32_t row_bytes;
    uint32_t total_bytes;
} SrGuestRectSpan;

static inline int sr_guest_rect_geometry(uint32_t base, uint32_t x, uint32_t y,
                                         uint32_t stride, uint32_t width,
                                         uint32_t rows, uint32_t bytes_per_pixel,
                                         SrGuestRectSpan *out) {
    SrGuestRectSpan span;
    if (width == 0u || rows == 0u) {
        span.first = base;
        span.row_pitch = 0u;
        span.row_bytes = 0u;
        span.total_bytes = 0u;
        if (out) *out = span;
        return 1;
    }
    if (bytes_per_pixel == 0u) return 0;

    uint32_t y_offset, first_pixel, first_offset, last_row;
    if (!sr_size_mul_ok(y, stride, &y_offset) ||
        !sr_size_add_ok(y_offset, x, &first_pixel) ||
        !sr_size_mul_ok(first_pixel, bytes_per_pixel, &first_offset) ||
        !sr_size_add_ok(base, first_offset, &span.first) ||
        !sr_size_mul_ok(stride, bytes_per_pixel, &span.row_pitch) ||
        !sr_size_mul_ok(width, bytes_per_pixel, &span.row_bytes) ||
        !sr_size_mul_ok(rows - 1u, span.row_pitch, &last_row) ||
        !sr_size_add_ok(last_row, span.row_bytes, &span.total_bytes))
        return 0;

    if (out) *out = span;
    return 1;
}

static inline int sr_guest_rect_readable(uint32_t base, uint32_t x, uint32_t y,
                                         uint32_t stride, uint32_t width,
                                         uint32_t rows, uint32_t bytes_per_pixel,
                                         SrGuestRectSpan *out) {
    SrGuestRectSpan span;
    if (!sr_guest_rect_geometry(base, x, y, stride, width, rows,
                                bytes_per_pixel, &span) ||
        !sr_guest_span_readable(span.first, span.total_bytes))
        return 0;
    if (out) *out = span;
    return 1;
}

static inline int sr_guest_rect_writable(uint32_t base, uint32_t x, uint32_t y,
                                         uint32_t stride, uint32_t width,
                                         uint32_t rows, uint32_t bytes_per_pixel,
                                         SrGuestRectSpan *out) {
    SrGuestRectSpan span;
    if (!sr_guest_rect_geometry(base, x, y, stride, width, rows,
                                bytes_per_pixel, &span) ||
        !sr_guest_span_writable(span.first, span.total_bytes))
        return 0;
    if (out) *out = span;
    return 1;
}
extern void sr_oor(uint32_t a, uint32_t v, int store);   /* records out-of-range access (diag) */
/* SR_HEAP_WATCH tracks allocator-owned free headers dynamically, so diagnostics survive
 * allocation-layout changes. The branch stays cold in normal runs; bulk native copy/clear
 * fast paths call sr_heap_note_bulk_write explicitly because they bypass MEM_W*. */
extern int g_sr_heap_watch_storage;  /* read as g_sr_heap_watch */
/* A store instrument's state (debug.h, #3978): read by a name that is not an lvalue and
 * written only by its setter, which notes the heap watch's armed bit. */
#define g_sr_heap_watch ((int)g_sr_heap_watch_storage)
static inline void sr_set_heap_watch(int value) {
    g_sr_heap_watch_storage = value;
    sr_store_armed_note(SR_STORE_ARMED_HEAP_WATCH, value != 0);
}
extern int g_sr_metadata_watch;
extern int g_hle_depth;
extern CpuState *s_cpu;

/* A matched address/value watch can request a bounded register snapshot at one
 * exact writer PC. This is observational and inactive unless both a watch and
 * SR_WATCH_CONTEXT_PC are configured. */
static inline void sr_log_mem_watch_context(uint32_t pc) {
    if (__builtin_expect(g_sr_mem_watch_context_pc == 0u ||
                         pc != g_sr_mem_watch_context_pc ||
                         g_sr_mem_watch_context_count >= g_sr_mem_watch_context_limit ||
                         s_cpu == NULL ||
                         (g_sr_mem_watch_context_fpr >= 0 &&
                          s_cpu->fi[g_sr_mem_watch_context_fpr] != g_sr_mem_watch_context_fpr_value), 1)) {
        return;
    }
    unsigned hit = ++g_sr_mem_watch_context_count;
    fprintf(stderr,
            "MEM_WATCH_CONTEXT pc=0x%08" PRIx32 " hit=%u last_yield_pc=0x%08" PRIx32 " hi=0x%08" PRIx32 " lo=0x%08" PRIx32 " fcr31=0x%08" PRIx32 " fpcond=%" PRIu32 "\n",
            pc, hit, s_cpu->pc, s_cpu->hi, s_cpu->lo, s_cpu->fcr31, s_cpu->fpcond);
    for (unsigned base = 0; base < 32; base += 8) {
        fprintf(stderr, "MEM_WATCH_CONTEXT_GPR");
        for (unsigned i = base; i < base + 8; i++) {
            fprintf(stderr, " r%u=0x%08" PRIx32, i, s_cpu->r[i]);
        }
        fputc('\n', stderr);
    }
    for (unsigned base = 0; base < 32; base += 8) {
        fprintf(stderr, "MEM_WATCH_CONTEXT_FPR");
        for (unsigned i = base; i < base + 8; i++) {
            fprintf(stderr, " f%u=0x%08" PRIx32, i, s_cpu->fi[i]);
        }
        fputc('\n', stderr);
    }
}

/* Bounded context for one exact generated store PC. Unlike value watches this
 * does not log unrelated stores that happen to carry the same common value. */
static inline void sr_log_store_context(uint32_t addr, uint32_t value,
                                        unsigned width, uint32_t pc) {
    if (__builtin_expect(g_sr_store_context_pc == 0u ||
                         pc != g_sr_store_context_pc ||
                         g_sr_store_context_count >= g_sr_store_context_limit ||
                         s_cpu == NULL, 1)) {
        return;
    }
    unsigned hit = ++g_sr_store_context_count;
    fprintf(stderr,
            "STORE_CONTEXT pc=0x%08" PRIx32 " hit=%u addr=0x%08" PRIx32 " width=%u val=0x%08" PRIx32 " last_yield_pc=0x%08" PRIx32 " hi=0x%08" PRIx32 " lo=0x%08" PRIx32 "\n",
            pc, hit, addr, width, value, s_cpu->pc, s_cpu->hi, s_cpu->lo);
    for (unsigned base = 0; base < 32; base += 8) {
        fprintf(stderr, "STORE_CONTEXT_GPR");
        for (unsigned i = base; i < base + 8; i++) {
            fprintf(stderr, " r%u=0x%08" PRIx32, i, s_cpu->r[i]);
        }
        fputc('\n', stderr);
    }
    for (unsigned base = 0; base < 32; base += 8) {
        fprintf(stderr, "STORE_CONTEXT_FPR");
        for (unsigned i = base; i < base + 8; i++) {
            fprintf(stderr, " f%u=0x%08" PRIx32, i, s_cpu->fi[i]);
        }
        fputc('\n', stderr);
    }
    if (g_sr_store_context_mem_gpr >= 0) {
        uint32_t base = s_cpu->r[g_sr_store_context_mem_gpr] +
                        g_sr_store_context_mem_offset;
        fprintf(stderr, "STORE_CONTEXT_MEM r%d+0x%08" PRIx32 " base=0x%08" PRIx32,
                g_sr_store_context_mem_gpr, g_sr_store_context_mem_offset, base);
        for (unsigned i = 0; i < g_sr_store_context_mem_words; i++) {
            uint32_t word_addr = base + i * 4u;
            uint32_t word = 0;
            if (sr_inrange_n(word_addr, 4u)) {
                sr_guest_vram_read_prepare_bytes(word_addr, 4u);
                if (sr_vram_cpu_aperture(word_addr) || sr_vram_cpu_aperture(word_addr + 3u)) {
                    for (uint32_t j = 0; j < 4u; j++)
                        word |= (uint32_t)SR_HOST(word_addr + j)[0] << (j * 8u);
                } else {
                    memcpy(&word, SR_HOST(word_addr), sizeof word);
                }
                fprintf(stderr, " w%u=0x%08" PRIx32, i, word);
            } else {
                fprintf(stderr, " w%u=<oor>", i);
            }
        }
        fputc('\n', stderr);
    }
    fflush(stderr);
}

void sr_heap_note_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc);
void sr_heap_note_bulk_write(uint32_t addr, uint32_t width, uint32_t pc);

static inline int sr_guest_vram_mapped_span(uint32_t addr, uint32_t width,
                                            uint32_t *physical_addr) {
    if (width == 0u || !sr_vram_cpu_aperture(addr) ||
        !sr_vram_cpu_aperture(addr + width - 1u) ||
        ((SR_PHYS(addr) >> 21) & 3u) !=
            ((SR_PHYS(addr + width - 1u) >> 21) & 3u) ||
        sr_guest_span_hits_swizzled_vram_mirror(addr, width)) return 0;
    if (physical_addr) *physical_addr = sr_vram_cpu_address(addr);
    return 1;
}

static inline void sr_guest_vram_read_prepare_bytes(uint32_t addr, uint32_t width) {
    if (!__builtin_expect(g_sr_vram_read_pending, 0)) return;
    if (!sr_vram_cpu_span_touches(addr, width)) return;
    uint32_t physical_addr;
    if (sr_guest_vram_mapped_span(addr, width, &physical_addr)) {
        sr_ge_vram_read_prepare(physical_addr, width);
        return;
    }
    for (uint32_t i = 0; i < width; i++) {
        uint32_t byte_addr = addr + i;
        if (sr_vram_cpu_aperture(byte_addr))
            sr_ge_vram_read_prepare(sr_vram_cpu_address(byte_addr), 1u);
    }
}

static inline void sr_guest_vram_write_prepare_bytes(uint32_t addr, uint32_t width) {
    if (!__builtin_expect(g_sr_vram_read_pending, 0)) return;
    if (!sr_vram_cpu_span_touches(addr, width)) return;
    if (sr_guest_vram_mapped_span(addr, width, NULL)) {
        sr_ge_vram_write_prepare(addr, width);
        return;
    }
    for (uint32_t i = 0; i < width; i++) {
        uint32_t byte_addr = addr + i;
        if (sr_vram_cpu_aperture(byte_addr))
            sr_ge_vram_write_prepare(byte_addr, 1u);
    }
}

static inline void sr_guest_vram_write_commit_bytes(uint32_t addr, uint32_t width) {
    if (width == 0u) return;
    if (sr_guest_vram_mapped_span(addr, width, NULL)) {
        sr_ge_vram_write_commit(addr, width);
        return;
    }
    if (!sr_vram_cpu_span_touches(addr, width)) {
        sr_ge_vram_write_commit(addr, width);
        return;
    }
    for (uint32_t i = 0; i < width; i++) {
        uint32_t byte_addr = addr + i;
        if (sr_vram_cpu_aperture(byte_addr))
            sr_ge_vram_write_commit(byte_addr, 1u);
    }
}

/* --- Bulk guest copies through the swizzled VRAM mirrors (#1049) -------------
 * sr_vram_cpu_address() applies the CPU-view transforms measured on a PSP-3000
 * (docs/HARDWARE_ORACLE.md, PSP-VRAM-MIRROR-001). The 0x04200000 view XORs the
 * offset with 0x2040 (bits 6 and 13), so each aligned 64-byte block stays
 * contiguous in physical VRAM. The 0x04600000 view also rotates bits 5..9, so
 * only each aligned 32-byte block does. The base and 0x04400000 views, RAM and
 * the rest of the arena are linear. One host pointer therefore covers at most
 * one such block of a swizzled view; sr_guest_host_run() returns how many
 * leading bytes of a span one host pointer covers. The helpers below walk a
 * span in those pieces with the per-piece VRAM read preparation and write
 * prepare/commit of the scalar accessors, so a bulk CPU copy lands where the
 * same copy made of scalar stores would. Each checks its whole span first and
 * touches no guest byte when the span leaves the arena. */
#define SR_VRAM_MIRROR_XOR_RUN    0x40u  /* 0x04200000 view: offset ^ 0x2040 */
#define SR_VRAM_MIRROR_ROTATE_RUN 0x20u  /* 0x04600000 view: bits 5..9 rotated */

static inline uint32_t sr_guest_host_run(uint32_t addr, uint32_t size) {
    const uint32_t phys = (uint32_t)SR_PHYS(addr);
    uint32_t run;
    if (phys < 0x04200000u) {
        run = 0x04200000u - phys;
    } else if (phys < 0x04400000u) {
        run = SR_VRAM_MIRROR_XOR_RUN - (phys & (SR_VRAM_MIRROR_XOR_RUN - 1u));
    } else if (phys < 0x04600000u) {
        run = 0x04600000u - phys;
    } else if (phys < 0x04800000u) {
        run = SR_VRAM_MIRROR_ROTATE_RUN - (phys & (SR_VRAM_MIRROR_ROTATE_RUN - 1u));
    } else {
        return size;
    }
    return run < size ? run : size;
}

/* Guest [src, src + size) to host memory. */
static inline int sr_guest_copy_in(void *host, uint32_t src, uint32_t size) {
    if (size == 0u) return 1;
    if (!host || !sr_inrange_n(src, size)) return 0;
    uint8_t *out = (uint8_t *)host;
    while (size != 0u) {
        const uint32_t run = sr_guest_host_run(src, size);
        sr_guest_vram_read_prepare_bytes(src, run);
        memcpy(out, SR_HOST(src), run);
        out += run;
        src += run;
        size -= run;
    }
    return 1;
}

/* Host memory to guest [dst, dst + size). */
static inline int sr_guest_copy_out(uint32_t dst, const void *host, uint32_t size) {
    if (size == 0u) return 1;
    if (!host || !sr_inrange_n(dst, size)) return 0;
    const uint8_t *in = (const uint8_t *)host;
    while (size != 0u) {
        const uint32_t run = sr_guest_host_run(dst, size);
        sr_guest_vram_write_prepare_bytes(dst, run);
        memcpy(SR_HOST(dst), in, run);
        sr_guest_vram_write_commit_bytes(dst, run);
        in += run;
        dst += run;
        size -= run;
    }
    return 1;
}

/* Fill guest [dst, dst + size) with one byte value. */
static inline int sr_guest_fill(uint32_t dst, uint8_t value, uint32_t size) {
    if (size == 0u) return 1;
    if (!sr_inrange_n(dst, size)) return 0;
    while (size != 0u) {
        const uint32_t run = sr_guest_host_run(dst, size);
        sr_guest_vram_write_prepare_bytes(dst, run);
        memset(SR_HOST(dst), value, run);
        sr_guest_vram_write_commit_bytes(dst, run);
        dst += run;
        size -= run;
    }
    return 1;
}

/* Physical arena bytes a span can reach, as one conservative interval: its own
 * linear range, widened to all of VRAM when any byte lies in the VRAM CPU
 * window (every view there maps into the 2 MiB at SR_VRAM_CPU_BASE). */
static inline void sr_guest_span_physical_hull(uint32_t addr, uint32_t size,
                                               uint32_t *lo, uint32_t *hi) {
    uint32_t first = (uint32_t)SR_PHYS(addr);
    uint32_t last = first + (size - 1u);
    if (sr_vram_cpu_span_touches(addr, size)) {
        if (first > SR_VRAM_CPU_BASE) first = SR_VRAM_CPU_BASE;
        if (last < SR_VRAM_CPU_BASE + 0x001FFFFFu) last = SR_VRAM_CPU_BASE + 0x001FFFFFu;
    }
    *lo = first;
    *hi = last;
}

/* Guest-to-guest copy with memmove semantics: the result equals reading the
 * whole source before writing any destination byte. Spans that avoid the
 * swizzled views keep the single host memmove. A span through a swizzled view
 * is copied piece by piece, each piece no longer than one host pointer covers
 * on either side; when the two spans cannot share a physical byte the pieces
 * are copied directly. Otherwise a swizzled view permutes bytes within VRAM,
 * so the spans' physical bytes can overlap in any order, and the source is
 * staged through host memory first. Returns 0, touching nothing, when a span
 * leaves the arena or the staging buffer cannot be allocated. */
static inline int sr_guest_memmove(uint32_t dst, uint32_t src, uint32_t size) {
    if (size == 0u) return 1;
    if (!sr_inrange_n(dst, size) || !sr_inrange_n(src, size)) return 0;
    if (!sr_guest_span_hits_swizzled_vram_mirror(dst, size) &&
        !sr_guest_span_hits_swizzled_vram_mirror(src, size)) {
        if (__builtin_expect(g_sr_vram_read_pending, 0) &&
            sr_vram_cpu_span_touches(src, size))
            sr_ge_vram_read_prepare(sr_vram_cpu_address(src), size);
        sr_guest_vram_write_prepare_bytes(dst, size);
        memmove(SR_HOST(dst), SR_HOST(src), size);
        sr_guest_vram_write_commit_bytes(dst, size);
        return 1;
    }
    uint32_t src_lo, src_hi, dst_lo, dst_hi;
    sr_guest_span_physical_hull(src, size, &src_lo, &src_hi);
    sr_guest_span_physical_hull(dst, size, &dst_lo, &dst_hi);
    if (src_hi < dst_lo || dst_hi < src_lo) {
        while (size != 0u) {
            uint32_t run = sr_guest_host_run(src, size);
            run = sr_guest_host_run(dst, run);
            sr_guest_vram_read_prepare_bytes(src, run);
            sr_guest_vram_write_prepare_bytes(dst, run);
            memcpy(SR_HOST(dst), SR_HOST(src), run);
            sr_guest_vram_write_commit_bytes(dst, run);
            src += run;
            dst += run;
            size -= run;
        }
        return 1;
    }
    uint8_t *staged = (uint8_t *)malloc(size);
    if (!staged) return 0;
    const int ok = sr_guest_copy_in(staged, src, size) &&
                   sr_guest_copy_out(dst, staged, size);
    free(staged);
    return ok;
}

/* The full scalar accessors. They stay out of line so the inline fast paths below stay
 * small in generated code, and stay `inline` so a unit that never calls one emits nothing;
 * GCC reports that pair under -Wattributes. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wattributes"
#endif
static inline __attribute__((noinline)) uint8_t sr_r8_slow(uint32_t a) {
    if (sr_inrange(a)) {
        uint8_t v;
        if (sr_vram_cpu_aperture(a)) {
            if (__builtin_expect(g_sr_vram_read_pending, 0))
                sr_ge_vram_read_prepare(sr_vram_cpu_address(a), 1u);
            v = *(uint8_t *)SR_HOST(a);
        } else {
            v = *(uint8_t *)SR_HOST_LINEAR(a);
        }
        return v;
    }
    sr_oor(a,0,0); return 0u;
}
static inline __attribute__((noinline)) uint16_t sr_r16_slow(uint32_t a) {
    if (sr_inrange_n(a, 2)) {
        if (sr_vram_cpu_span_touches(a, 2u)) {
            sr_guest_vram_read_prepare_bytes(a, 2u);
            uint16_t v = (uint16_t)SR_HOST(a)[0] |
                         (uint16_t)((uint16_t)SR_HOST(a + 1u)[0] << 8);
            return v;
        }
        uint16_t v; memcpy(&v, SR_HOST_LINEAR(a), sizeof v);
        return v;
    }
    sr_oor(a,0,0); return 0u;
}
static inline __attribute__((noinline)) uint32_t sr_r32_slow(uint32_t a) {
    if ((a & 0xFFFFFFFC) == 0x04084000) {
        extern uint32_t sr_get_ge_status(void);
        return sr_get_ge_status();
    }
    if (sr_inrange_n(a, 4)) {
        if (sr_vram_cpu_span_touches(a, 4u)) {
            sr_guest_vram_read_prepare_bytes(a, 4u);
            uint32_t v = 0u;
            for (uint32_t i = 0; i < 4u; i++)
                v |= (uint32_t)SR_HOST(a + i)[0] << (i * 8u);
            return v;
        }
        uint32_t v; memcpy(&v, SR_HOST_LINEAR(a), sizeof v);
        return v;
    }
    sr_oor(a,0,0); return 0u;
}
/* A store while SR_WATCH is armed (#2809), kept whole out of line and cold so that with the
 * watch off each slow store helper below takes one predicted-false flag check and nothing
 * else. A store the range covers first reads the bytes it replaces, through the CPU
 * read-prepare hook, so a VRAM byte the GPU wrote since the last CPU read is the value a
 * guest load would see; that read can make the renderer read VRAM back where the store alone
 * would not. The store then lands exactly as the slow helpers land it, byte by byte, and the
 * hit is reported with ra and sp from the scheduler's current register file, s_cpu, which is
 * the running thread's CpuState ($ra is r[31], $sp is r[29]). Under the opt-in
 * --promote-registers build a store inside a promoted run sees the values written back at the
 * run's start, and an HLE host store reports the thread that made the call. The recorder fills
 * in the thread from the source the scheduler registers, so a host without the scheduler links
 * these helpers too. */
static inline __attribute__((noinline, cold)) void sr_watch_armed_store(uint32_t a, uint32_t v,
                                                                       uint32_t width,
                                                                       uint32_t pc) {
    const int covered = sr_watch_covers(a, width);
    uint32_t old = 0u;
    if (covered) {
        sr_guest_vram_read_prepare_bytes(a, width);
        for (uint32_t i = 0u; i < width; i++)
            old |= (uint32_t)SR_HOST(a + i)[0] << (8u * i);
    }
    if (sr_vram_cpu_span_touches(a, width)) {
        if (__builtin_expect(g_sr_vram_read_pending, 0))
            sr_guest_vram_write_prepare_bytes(a, width);
        for (uint32_t i = 0u; i < width; i++)
            SR_HOST(a + i)[0] = (uint8_t)(v >> (i * 8u));
        sr_guest_vram_write_commit_bytes(a, width);
    } else {
        for (uint32_t i = 0u; i < width; i++)
            SR_HOST_LINEAR(a)[i] = (uint8_t)(v >> (i * 8u));
    }
    if (!covered) return;
    SrWatchHit hit;
    hit.pc = pc;
    hit.addr = a;
    hit.value = v;
    hit.width = width;
    hit.old_value = old;
    hit.has_cpu = s_cpu != NULL;
    hit.ra = s_cpu ? s_cpu->r[31] : 0u;
    hit.sp = s_cpu ? s_cpu->r[29] : 0u;
    hit.thread = 0u;
    sr_watch_store(&hit);
}
static inline __attribute__((noinline)) void sr_w8_pc_slow(uint32_t a, uint8_t v, uint32_t pc) {
    if (__builtin_expect(g_sr_store_context_pc != 0u, 0)) sr_log_store_context(a, v, 1u, pc);
    if (__builtin_expect(g_sr_last_writer_enabled, 0)) sr_note_mem_write(a, 1u, v, pc);
    if (sr_check_mem_watch_width(a, 1u, v, 1, pc)) sr_log_mem_watch_context(pc);
    if (__builtin_expect(g_sr_heap_watch, 0)) sr_heap_note_write(a, 1u, v, pc);
    if (sr_inrange(a)) {
        if (__builtin_expect(SR_WATCH_ACTIVE(), 0)) {
            sr_watch_armed_store(a, v, 1u, pc);
            return;
        }
        if (sr_vram_cpu_aperture(a)) {
            if (__builtin_expect(g_sr_vram_read_pending, 0))
                sr_guest_vram_write_prepare_bytes(a, 1u);
            *(uint8_t *)SR_HOST(a) = v;
            sr_guest_vram_write_commit_bytes(a, 1u);
        } else {
            *(uint8_t *)SR_HOST_LINEAR(a) = v;
        }
    } else sr_oor(a, v, 1);
}
static inline __attribute__((noinline)) void sr_w16_pc_slow(uint32_t a, uint16_t v, uint32_t pc) {
    if (__builtin_expect(g_sr_store_context_pc != 0u, 0)) sr_log_store_context(a, v, 2u, pc);
    if (__builtin_expect(g_sr_last_writer_enabled, 0)) sr_note_mem_write(a, 2u, v, pc);
    if (sr_check_mem_watch_width(a, 2u, v, 1, pc)) sr_log_mem_watch_context(pc);
    if (__builtin_expect(g_sr_heap_watch, 0)) sr_heap_note_write(a, 2u, v, pc);
    if (sr_inrange_n(a, 2)) {
        if (__builtin_expect(SR_WATCH_ACTIVE(), 0)) {
            sr_watch_armed_store(a, v, 2u, pc);
            return;
        }
        if (sr_vram_cpu_span_touches(a, 2u)) {
            if (__builtin_expect(g_sr_vram_read_pending, 0))
                sr_guest_vram_write_prepare_bytes(a, 2u);
            for (uint32_t i = 0; i < 2u; i++)
                SR_HOST(a + i)[0] = (uint8_t)(v >> (i * 8u));
            sr_guest_vram_write_commit_bytes(a, 2u);
        } else {
            memcpy(SR_HOST_LINEAR(a), &v, sizeof v);
        }
    } else sr_oor(a, v, 1);
}
static inline __attribute__((noinline)) void sr_w32_pc_slow(uint32_t a, uint32_t v, uint32_t pc) {
    if (__builtin_expect(g_sr_store_context_pc != 0u, 0)) sr_log_store_context(a, v, 4u, pc);
    if (__builtin_expect(g_sr_last_writer_enabled, 0)) sr_note_mem_write(a, 4u, v, pc);
    if (sr_check_mem_watch_width(a, 4u, v, 1, pc)) sr_log_mem_watch_context(pc);
    if (__builtin_expect(g_sr_heap_watch, 0)) sr_heap_note_write(a, 4u, v, pc);
    if (sr_inrange_n(a, 4)) {
        if (__builtin_expect(SR_WATCH_ACTIVE(), 0)) {
            sr_watch_armed_store(a, v, 4u, pc);
            return;
        }
        if (sr_vram_cpu_span_touches(a, 4u)) {
            if (__builtin_expect(g_sr_vram_read_pending, 0))
                sr_guest_vram_write_prepare_bytes(a, 4u);
            for (uint32_t i = 0; i < 4u; i++)
                SR_HOST(a + i)[0] = (uint8_t)(v >> (i * 8u));
            sr_guest_vram_write_commit_bytes(a, 4u);
        } else {
            memcpy(SR_HOST_LINEAR(a), &v, sizeof v);
        }
    } else sr_oor(a, v, 1);
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

/* The accessors guest code calls on every load and store. Main RAM with no store
 * instrumentation armed is a plain host access. The GE can also accept an aligned
 * VRAM word directly. All other accesses take the *_slow body. */
static inline uint32_t sr_ram_offset(uint32_t a) { return SR_PHYS(a) - SR_RAM_BASE; }
/* No store instrument armed: one load of their armed word (debug.h, #3978). */
static inline int sr_store_plain(void) {
    return sr_store_armed() == 0u;
}
static inline uint8_t sr_r8(uint32_t a) {
    const uint32_t o = sr_ram_offset(a);
    if (__builtin_expect(o < SR_GUEST_RAM_SIZE, 1)) return g_mem[o];
    return sr_r8_slow(a);
}
static inline uint16_t sr_r16(uint32_t a) {
    const uint32_t o = sr_ram_offset(a);
    if (__builtin_expect(o <= SR_GUEST_RAM_SIZE - 2u, 1)) { uint16_t v; memcpy(&v, g_mem + o, 2); return v; }
    return sr_r16_slow(a);
}
static inline uint32_t sr_r32(uint32_t a) {
    const uint32_t o = sr_ram_offset(a);
    if (__builtin_expect(o <= SR_GUEST_RAM_SIZE - 4u, 1)) { uint32_t v; memcpy(&v, g_mem + o, 4); return v; }
    return sr_r32_slow(a);
}
static inline void sr_w8_pc(uint32_t a, uint8_t v, uint32_t pc) {
    const uint32_t o = sr_ram_offset(a);
    if (__builtin_expect(o < SR_GUEST_RAM_SIZE && sr_store_plain(), 1)) { g_mem[o] = v; return; }
    sr_w8_pc_slow(a, v, pc);
}
static inline void sr_w16_pc(uint32_t a, uint16_t v, uint32_t pc) {
    const uint32_t o = sr_ram_offset(a);
    if (__builtin_expect(o <= SR_GUEST_RAM_SIZE - 2u && sr_store_plain(), 1)) { memcpy(g_mem + o, &v, 2); return; }
    sr_w16_pc_slow(a, v, pc);
}
static inline void sr_w32_pc(uint32_t a, uint32_t v, uint32_t pc) {
    const uint32_t o = sr_ram_offset(a);
    if (__builtin_expect(o <= SR_GUEST_RAM_SIZE - 4u && sr_store_plain(), 1)) { memcpy(g_mem + o, &v, 4); return; }
    /* All four views preserve the low five bits, so an aligned word stays in one page. */
    if (sr_vram_cpu_aperture(a) && !(a & 3u) && sr_store_plain() &&
        sr_ge_vram_store_word && sr_ge_vram_store_word(a, v)) return;
    sr_w32_pc_slow(a, v, pc);
}
static inline void sr_w8 (uint32_t a, uint8_t v) { sr_w8_pc(a, v, 0); }
static inline void sr_w16(uint32_t a, uint16_t v) { sr_w16_pc(a, v, 0); }
static inline void sr_w32(uint32_t a, uint32_t v) { sr_w32_pc(a, v, 0); }

/* Native bulk copy/fill bodies (#1170).  The generated stubs that called them in
 * place of a title's own copy and fill routines were retired under #363, so no
 * generated code reaches them now; the native selftests still do.  They keep
 * the same VRAM coherence contract as the MEM_* accessors and
 * h_Memcpy/h_Memset: a renderer-owned source is read back before the host
 * pointer is formed, and the destination is prepared and committed so GPU
 * targets and cached textures observe the store.  A span
 * through a swizzled VRAM mirror is copied in measured-contiguous pieces
 * (sr_guest_memmove/sr_guest_fill, #1049), as the translated body's scalar
 * stores would land it. */
static inline void sr_native_memmove(uint32_t dest, uint32_t src, uint32_t size, uint32_t pc) {
    if (size > 0u && size < 0x04000000u &&
        sr_inrange_n(dest, size) && sr_inrange_n(src, size)) {
        if (g_sr_heap_watch) sr_heap_note_bulk_write(dest, size, pc);
        if (sr_guest_memmove(dest, src, size)) return;
    }
    if (size) {
        sr_oor(dest, 0u, 1); sr_oor(src, 0u, 0);
    }
}
static inline void sr_native_memset(uint32_t dest, uint8_t val, uint32_t size, uint32_t pc) {
    if (size > 0u && size < 0x04000000u && sr_inrange_n(dest, size)) {
        if (g_sr_heap_watch) sr_heap_note_bulk_write(dest, size, pc);
        sr_guest_fill(dest, val, size);
    } else if (size) {
        sr_oor(dest, val, 1);
    }
}

/* The PSP maps nothing below the scratchpad at 0x00010000, so a null base plus a field
 * offset faults there. A zero-based image occupies that range in this arena, where the same
 * access would read the image's first bytes and run on. Generated code for such an image
 * defines SR_NULL_PAGE_GUARD (tools/codegen.py), and its data accesses stop by name instead
 * (#363). Runtime code keeps the plain accessors: it reads the image for its own reasons and
 * reports the bad guest pointers it is handed. */
#define SR_PSP_UNMAPPED_END 0x00010000u
__attribute__((noreturn, cold)) void sr_null_data_pointer(uint32_t address, const char *function);
static inline uint32_t sr_null_page_checked(uint32_t address, const char *function) {
    if (__builtin_expect(SR_PHYS(address) < SR_PSP_UNMAPPED_END, 0))
        sr_null_data_pointer(address, function);
    return address;
}
#define SR_DATA_ADDRESS(a) sr_null_page_checked((uint32_t)(a), __func__)
/* A span a generated body touches in one native pass, such as a fill or copy standing in
 * for a translated loop. An empty span touches nothing; any other stops at its lowest
 * address before a byte moves. */
static inline uint32_t sr_null_span_checked(uint32_t address, uint32_t size, const char *function) {
    return size ? sr_null_page_checked(address, function) : address;
}

#ifdef SR_NULL_PAGE_GUARD
#define MEM_R8(a)   sr_r8(SR_DATA_ADDRESS(a))
#define MEM_R16(a)  sr_r16(SR_DATA_ADDRESS(a))
#define MEM_R32(a)  sr_r32(SR_DATA_ADDRESS(a))
#define MEM_W8(a,v)  sr_w8(SR_DATA_ADDRESS(a), (uint8_t)(v))
#define MEM_W16(a,v) sr_w16(SR_DATA_ADDRESS(a), (uint16_t)(v))
#define MEM_W32(a,v) sr_w32(SR_DATA_ADDRESS(a), (uint32_t)(v))
#define MEM_W8_PC(a,v,pc)  sr_w8_pc(SR_DATA_ADDRESS(a), (uint8_t)(v), (pc))
#define MEM_W16_PC(a,v,pc) sr_w16_pc(SR_DATA_ADDRESS(a), (uint16_t)(v), (pc))
#define MEM_W32_PC(a,v,pc) sr_w32_pc(SR_DATA_ADDRESS(a), (uint32_t)(v), (pc))
#else
#define MEM_R8(a)   sr_r8(a)
#define MEM_R16(a)  sr_r16(a)
#define MEM_R32(a)  sr_r32(a)
#define MEM_W8(a,v)  sr_w8((a), (uint8_t)(v))
#define MEM_W16(a,v) sr_w16((a), (uint16_t)(v))
#define MEM_W32(a,v) sr_w32((a), (uint32_t)(v))
#define MEM_W8_PC(a,v,pc)  sr_w8_pc((a), (uint8_t)(v), (pc))
#define MEM_W16_PC(a,v,pc) sr_w16_pc((a), (uint16_t)(v), (pc))
#define MEM_W32_PC(a,v,pc) sr_w32_pc((a), (uint32_t)(v), (pc))
#endif

/* Generated bulk code forms a host pointer only through SR_HOST(SR_DATA_SPAN(a, n)), and the
 * native memmove/memset bodies check both spans the same way, so a null base stops as it would
 * in a translated loop. */
#ifdef SR_NULL_PAGE_GUARD
#define SR_DATA_SPAN(a, n) sr_null_span_checked((uint32_t)(a), (uint32_t)(n), __func__)
static inline void sr_native_memmove_checked(uint32_t dest, uint32_t src, uint32_t size, uint32_t pc,
                                             const char *function) {
    sr_native_memmove(sr_null_span_checked(dest, size, function),
                      sr_null_span_checked(src, size, function), size, pc);
}
static inline void sr_native_memset_checked(uint32_t dest, uint8_t val, uint32_t size, uint32_t pc,
                                            const char *function) {
    sr_native_memset(sr_null_span_checked(dest, size, function), val, size, pc);
}
#define sr_native_memmove(dest, src, size, pc) \
    sr_native_memmove_checked((dest), (src), (size), (pc), __func__)
#define sr_native_memset(dest, val, size, pc) \
    sr_native_memset_checked((dest), (val), (size), (pc), __func__)
#else
#define SR_DATA_SPAN(a, n) ((uint32_t)(a))
#endif

void  sr_mem_init(void);
void  sr_mem_reset(void);              /* LoadExec: zero guest RAM and retire executable spans */
/* The guest arena is guest physical [0, SR_GUEST_ARENA_SIZE). Before the first sr_mem_init the
 * program may hand over the arena to use: size zeroed bytes, size equal to SR_GUEST_ARENA_SIZE,
 * that stay valid for the life of the process. False, and private memory as always, when memory
 * is already set up or the arena does not fit. recomp.c neither knows nor asks where it is from. */
#ifdef SR_LITE_COMPACT_MEMORY
/* Packed host backing in RAM / eDRAM / scratchpad / optional flat-image order. */
#define SR_GUEST_ARENA_SIZE (SR_GUEST_RAM_SIZE + SR_LITE_VRAM_SIZE + SR_LITE_SCRATCH_SIZE + SR_LITE_FLAT_IMAGE_BYTES)
#else
#define SR_GUEST_ARENA_SIZE SR_GUEST_RAM_END
#endif
bool  sr_mem_adopt_arena(uint8_t *arena, size_t size);
void  sr_load_segment(uint32_t vaddr, const void *data, uint32_t len);
/* The main image's bounds, as physical addresses (SR_PHYS) whatever alias it was loaded through. */
uint32_t sr_loaded_end(void);   /* highest guest address the loader wrote (module end incl. BSS) */
uint32_t sr_loaded_base(void);  /* lowest guest address the loader wrote; UINT32_MAX when none */
uint32_t sr_loaded_alias(void); /* what to add to either for the address the program is linked at */
void  sr_loaded_end_set(uint32_t end); /* host loader seed for a new package program */

/* Backing store for the game's newlib allocation API (see tools/codegen.py custom
 * stubs). The retail memalign/realloc bodies edit dlmalloc metadata directly, so every
 * metadata-manipulating entry point must stay on this host allocator's header ABI. */
uint32_t sr_newlib_malloc(uint32_t size, uint32_t guest_ra);
void     sr_newlib_free(uint32_t ptr, uint32_t guest_ra);
uint32_t sr_newlib_memalign(uint32_t alignment, uint32_t size, uint32_t guest_ra);
uint32_t sr_newlib_realloc(uint32_t ptr, uint32_t size, uint32_t guest_ra);

/* Unaligned word access (MIPS LWL/LWR/SWL/SWR), little-endian, matching PPSSPP's
 * interpreter. The load forms take the current rt and the effective address and return the
 * merged register value; the store forms read-modify-write the aligned word at addr&~3. */
uint32_t sr_lwl(uint32_t rtv, uint32_t addr);
uint32_t sr_lwr(uint32_t rtv, uint32_t addr);
void     sr_swl(uint32_t addr, uint32_t rtv);
void     sr_swr(uint32_t addr, uint32_t rtv);
void     sr_swl_pc(uint32_t addr, uint32_t rtv, uint32_t pc);
void     sr_swr_pc(uint32_t addr, uint32_t rtv, uint32_t pc);
#ifdef SR_NULL_PAGE_GUARD
#define sr_lwl(rtv, a) sr_lwl((rtv), SR_DATA_ADDRESS(a))
#define sr_lwr(rtv, a) sr_lwr((rtv), SR_DATA_ADDRESS(a))
#define sr_swl_pc(a, rtv, pc) sr_swl_pc(SR_DATA_ADDRESS(a), (rtv), (pc))
#define sr_swr_pc(a, rtv, pc) sr_swr_pc(SR_DATA_ADDRESS(a), (rtv), (pc))
#endif
void     sr_break(CpuState *s, uint32_t code, uint32_t pc);
void     sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc);
uint32_t sr_bitrev(uint32_t x);
/* The renderer notices of an inline data-cache `cache` instruction (#3754), defined in
 * hle_cache_dma.c beside the sceKernelDcache* handlers that give the same notices. */
#define SR_DCACHE_LINE_BYTES 64u
void     sr_dcache_line_notify_gpu(uint32_t addr);
void     sr_dcache_all_notify_gpu(void);

/* Fired-patch report (#1274), defined in title_config.c and declared in title_config.h
 * too: generated code calls it where a codegen temporary compatibility patch applies. */
void sr_compat_fired(const char *collection, uint32_t anchor, const char *name);

/* Format the guest string at `fmt` with variadic words starting in register
 * `first_reg` into a bounded host buffer (NUL-terminated; never guest-visible).
 * Returns the full formatted length, as printf does. */
int sr_guest_format_host(CpuState *s, uint32_t fmt, uint32_t first_reg,
                         char *buf, int cap);

/* Bounded SysclibForKernel snprintf subset. The caller validates the guest format
 * string. Returns the rendered length or -1 for an unsupported call. */
#define SR_SYSCLIB_SNPRINTF_LIMIT 4096
int sr_guest_format_sysclib_snprintf(CpuState *s, uint32_t fmt, char *buf, int cap);

/* VFPU source/destination prefix application (ARCHITECTURE section 6.4), ported from
 * PPSSPP. sr_vread reads n lanes from physical indices idx[], then applies a source
 * prefix (swizzle/abs/negate/constant). sr_vwrite applies the destination prefix
 * (saturate) and write mask, then stores. The prefix value comes from s->vfpuCtrl. */
void sr_vread(float *r, const CpuState *s, const uint8_t *idx, int n, uint32_t prefix);
void sr_vwrite(CpuState *s, const uint8_t *idx, float *d, int n, uint32_t dprefix);

/* The VFPU sum-of-products adder (sr_vfpu_dot_bits in recomp.c, PSP-VFPU-FUNNEL-001 and
 * the unrecorded vfpu-wide-dot-matrix read): sum(a[i] * b[i]) for i < n <= 4, with the products aligned and
 * summed in integers, not as a chain of float adds. sr_vfpu_interp and the generated code
 * call it for vdot, vhdp, vcrsp, vqmul, vmmul, vtfm and vhtfm; vfad and vavg run on it too.
 * The caller negates an operand for a subtracted term. It is out of line: inlined, a
 * 16-lane vmmul.q body grew about twenty-fold. */
uint32_t sr_vfpu_dot_bits(const uint32_t *a, const uint32_t *b, int n);
static inline float sr_vfpu_sop(const float *fa, const float *fb, int n) {
    uint32_t a[4], b[4];
    for (int i = 0; i < n; i++) {
        memcpy(&a[i], &fa[i], 4);
        memcpy(&b[i], &fb[i], 4);
    }
    const uint32_t r = sr_vfpu_dot_bits(a, b, n);
    float out;
    memcpy(&out, &r, 4);
    return out;
}

/* VFPU prefix rules beyond sr_vread/sr_vwrite, shared by the generated code and sr_vfpu_interp
 * (issue #5706). The words are pspautotests 49ed32cd tests/cpu/vfpu, recorded on a PSP;
 * check_pspautotests_prefixes in tests/native/vfpu_interp_selftest.c pins them. A prefix keeps
 * lane i's swizzle in bits 2i..2i+1, abs in bit 8+i, constant in 12+i and negate in 16+i. */
#define SR_VFPU_PFX_ID    0xe4u
#define SR_VFPU_PFX_CONST 0xf000u

/* The lanes below n whose swizzle names a lane at or past n (bit i for lane i). */
static inline uint32_t sr_vfpu_pfx_outside(uint32_t prefix, int n) {
    uint32_t lanes = 0u;
    if (prefix == SR_VFPU_PFX_ID || n >= 4) return 0u;
    for (int i = 0; i < n; i++)
        if (!((prefix >> (12 + i)) & 1u) && ((prefix >> (2 * i)) & 3u) >= (uint32_t)n) lanes |= 1u << i;
    return lanes;
}

/* A lane with an operand from outside the width is +0, not a result over 0 and whatever its negate bit says:
 * vadd, vsub, vmul, vscl, vmov, vabs, vneg, vsat0, vsat1, vmin, vmax, vscmp, vsge, vslt and vcmov, the last column
 * of vmscl and vmmov, and the last lane of the forms below. Recorded: vadd.s/.p/.t (prefix_ctrl.expected and
 * prefix_sat.expected) and, at .t, vmov to vslt and vcmovt with conditions 1 and 6 (PSP-VFPU-PREFIX-003; vneg.t is
 * its one negated lane). PSP-VFPU-PREFIX-004 adds narrow arithmetic, moves and conditional moves.
 * Unrecorded widths and conditions follow the same rule by extension. */
static inline void sr_vfpu_zero_outside(float *d, int n, uint32_t sp, uint32_t tp) {
    const uint32_t lanes = sr_vfpu_pfx_outside(sp, n) | sr_vfpu_pfx_outside(tp, n);
    for (int i = 0; i < n && lanes != 0u; i++)
        if ((lanes >> i) & 1u) d[i] = 0.0f;
}

/* vrcp, vrsq, vsin, vcos, vexp2, vlog2, vsqrt, vasin, their negated forms, and vdiv: a prefix
 * reaches only the last lane, by the fields of lane 0 and the rule of .s (prefix_sat.expected,
 * prefix_consume.expected). The other lanes read and write as with no prefix. The caller applies
 * sr_vfpu_last_lane_zero before the NaN trap, so a report shows the lane as it is written. */
static inline void sr_vfpu_last_lane_read(float *r, const CpuState *s, const uint8_t *idx, int n, uint32_t prefix) {
    sr_vread(r, s, idx, n, SR_VFPU_PFX_ID);
    if (prefix != SR_VFPU_PFX_ID) sr_vread(r + n - 1, s, idx + n - 1, 1, prefix);
}
static inline void sr_vfpu_last_lane_zero(float *d, int n, uint32_t sp, uint32_t tp) {
    sr_vfpu_zero_outside(d + n - 1, 1, sp, tp);
}
static inline void sr_vfpu_last_lane_write(CpuState *s, const uint8_t *idx, float *d, int n, uint32_t dprefix) {
    sr_vwrite(s, idx, d, n - 1, 0u);
    sr_vwrite(s, idx + n - 1, d + n - 1, 1, dprefix);
}

/* The product unit sums four lanes at every width n: a constant past the width, or a swizzle there that
 * names a lane inside it, joins the sum, and a lane with an operand from outside the width adds nothing,
 * whatever the other operand is (PSP-VFPU-PREFIX-002: vfad, vavg, vdet, vhdp, vqmul, vcrsp, vtfm, vhtfm,
 * vmmul; prefix_lanes.expected for vdot). sr_vfpu_read4 reads one operand and returns those lanes. */
static inline uint32_t sr_vfpu_read4(float *r, const CpuState *s, const uint8_t *idx, int n, uint32_t prefix) {
    uint8_t lanes[4];
    uint32_t outside = 0u;
    for (int i = 0; i < 4; i++) lanes[i] = idx[i < n ? i : 0];
    sr_vread(r, s, lanes, 4, prefix);
    for (int i = 0; i < 4; i++) {
        if (((prefix >> (12 + i)) & 1u) || ((prefix >> (2 * i)) & 3u) < (uint32_t)n) continue;
        r[i] = 0.0f;
        outside |= 1u << i;
    }
    return outside;
}
static inline float sr_vfpu_dot4(float *a, float *b, const CpuState *s, const uint8_t *si, uint32_t sp,
                                 const uint8_t *ti, uint32_t tp, int n) {
    const uint32_t outside = sr_vfpu_read4(a, s, si, n, sp) | sr_vfpu_read4(b, s, ti, n, tp);
    for (int i = 0; i < 4; i++)
        if ((outside >> i) & 1u) a[i] = b[i] = 0.0f;
    return sr_vfpu_sop(a, b, 4);
}

/* n constant lanes, each the table's entry idx (2 bits a lane, as a swizzle), under the user's abs and
 * negate bits: 0 with abs is 3 and 1 with abs is 1/3 (PSP-VFPU-PREFIX-002: vmidt, vsgn, vsocp, vfad). */
static inline void sr_vfpu_const_read(float *r, const CpuState *s, int n, uint32_t idx, uint32_t prefix) {
    static const uint8_t any[4] = {0, 0, 0, 0}; /* a constant lane does not use its register */
    sr_vread(r, s, any, n, (prefix & 0xf0f00u) | SR_VFPU_PFX_CONST | idx);
}

/* The T operand of vscl and of vmscl's last column: one register in every lane, under the prefix's abs, constant and
 * negate bits. The swizzle is the scalar's own row, not the prefix's, so a constant lane is entry `row` of the table:
 * 0 (3 with abs) in row 0, then 1 (1/3), 2 (1/4) and 1/2 (1/6). PSP-VFPU-PREFIX-002 and -003 record row 0, -004 rows
 * 1 to 3. Rows 1 to 3 are derived from hrydgard/ppsspp bbdc8a8f9847ba777056e8f11f9406cc1c8e18c0,
 * Core/MIPS/MIPSIntVFPU.cpp Int_VScl and Int_Vmscl. */
static inline void sr_vfpu_scalar_read(float *r, const CpuState *s, uint8_t idx, int n, uint32_t prefix) {
    const uint8_t lanes[4] = {idx, idx, idx, idx};
    const uint32_t row = idx & 3u, constants = (prefix >> 12) & ((1u << n) - 1u);
    prefix &= ~0xffu;
    if (row != 0u && constants != 0u) {
        for (int i = 0; i < n; i++)
            if ((constants >> i) & 1u) prefix |= row << (2 * i);
    }
    sr_vread(r, s, lanes, n, prefix ? prefix : SR_VFPU_PFX_ID);
}

/* vneg sets every lane's negate bit, so a lane the prefix already negates stays negated, and
 * vabs sets the abs bit under the prefix's own negate (prefix_consume.expected). In a constant lane that
 * bit selects the other constant, so vabs of the constant 0 is 3 (PSP-VFPU-PREFIX-003, vabs.t). */
static inline uint32_t sr_vfpu_neg_prefix(uint32_t sp) { return sp | 0xf0000u; }
static inline uint32_t sr_vfpu_abs_prefix(uint32_t sp) { return sp | 0xf00u; }

/* vcrs.t is vmul.t with both swizzles fixed, S to y,z,x and T to z,x,y; the other fields keep
 * their lanes (prefix_consume.expected vcrs.t records the S swizzle being ignored and a negate on
 * every lane; that a constant's index is the fixed swizzle follows vscl.q). */
static inline uint32_t sr_vfpu_swizzled_prefix(uint32_t prefix, uint32_t swizzle) {
    return (prefix & ~0xffu) | swizzle;
}
#define SR_VFPU_VCRS_S 0xc9u /* y, z, x, w */
#define SR_VFPU_VCRS_T 0xd2u /* z, x, y, w */

/* The prefixes are as vpfxs/vpfxt/vpfxd leave them once consumed. */
static inline int sr_vfpu_pfx_none(const CpuState *s) {
    return s->vfpuCtrl[0] == SR_VFPU_PFX_ID && s->vfpuCtrl[1] == SR_VFPU_PFX_ID && s->vfpuCtrl[2] == 0u;
}
/* An integer unpack (vuc2i, vc2i, vus2i, vs2i) whose S swizzle leaves the width replays an earlier
 * word of the prefix unit (prefix_unpack.expected), which nothing here models: it is refused. */
static inline int sr_vfpu_unpack_unrecorded(uint32_t sp, int n) { return sr_vfpu_pfx_outside(sp, n) != 0u; }

/* The prefix a form reads where the PSP fixes some of its fields (PSP-VFPU-PREFIX-002). vhdp and
 * vhtfm: lane k is the constant 1 under the user's abs and negate. vqmul's last lane and z of vcrsp.t:
 * T's swizzle and negate bits are the form's. vdet: T's lanes 0 and 1 are (y, x), with lane 1's negate
 * bit always set; the rest is the user's (pspautotests 49ed32cd prefix_lanes.expected has constants in
 * lanes 2 and 3 of vdet.p; PSP-VFPU-PREFIX-003 has .t and .q). */
static inline uint32_t sr_vfpu_one_lane(uint32_t prefix, int k) {
    return (prefix & ~(3u << (2 * k))) | (1u << (2 * k)) | (0x1000u << k);
}
static inline uint32_t sr_vfpu_vqmul_t(uint32_t tp) { return (tp & 0xff00u) | 0x700e4u; }
static inline uint32_t sr_vfpu_vcrsp_t(uint32_t tp) { return (tp & 0xff00u) | 0x200b1u; }
static inline uint32_t sr_vfpu_vdet_t(uint32_t tp) { return (tp & 0xffff0u) | 0x20001u; }

/* vdet at .p/.t/.q: s.x * t.y - s.y * t.x, plus s.z * t.z and s.w * t.w at .t and .q, as one
 * sum of products, T taken as (t.y, -t.x, t.z, t.w). pspautotests e37443a6 tests/cpu/vfpu
 * (recorded on a PSP): vector.expected's 25 vdet_p rows (s = (1, 2), t = (-0.1, 1000) gives
 * 1000.199951, 0x447a0ccc, where a rounded product and a rounded subtract give 0x447a0ccd),
 * nan_gen.expected's 0x7f800001 for inf * 0 and inf - inf, signed_zero.expected's +0 for every
 * zero sum and 0xc0000000 for 1 - 1, and undefined.expected's one .p, .t and .q word each.
 * This is the form with no prefix; under one it is sr_vfpu_dot4 with sr_vfpu_vdet_t. */
static inline float sr_vfpu_det(const float *fs, const float *ft, int n) {
    float t[4];
    uint32_t tx;
    memcpy(&tx, &ft[0], 4);
    tx ^= 0x80000000u;
    t[0] = ft[1];
    memcpy(&t[1], &tx, 4);
    for (int i = 2; i < n; i++) t[i] = ft[i];
    return sr_vfpu_sop(fs, t, n);
}

/* vadd, vsub, vmul, vscl and vdiv lane arithmetic from PSP-VFPU-BASICARITH-001
 * (PSP-3000, 2026-11-08, issue #326; 20 operand classes). C leaves the NaN that a NaN-producing operation
 * returns to the host, so the generated code and sr_vfpu_interp, each compiled on its own,
 * call these helpers for every lane operation. IEEE float32 with denormals flushed to a zero of
 * their sign on input. The output flush is measured only for vdiv (1 / 2^127 and 1 / FLT_MAX
 * give +0); the 20 classes reach no denormal result of vadd, vsub or vmul, so their output
 * flush extends the vdiv result by rule and is pinned by derived cells, not console ones. A NaN result
 * is never an input payload: vadd and vsub give 0x7f800001 for a NaN operand or Inf - Inf,
 * and vmul, vscl and vdiv give 0x7f800001 with the sign bit XOR of the two operand signs
 * for a NaN operand, 0 * Inf, 0 / 0 or Inf / Inf. vdiv was measured at .s only; the other
 * widths use the same lane rule. vmscl and the three products of vcrs.t use the vmul rule.
 * PSP-VFPU-WIDEROPS-001 records a positive NaN, positive infinity and a denormal in the
 * first vcrs.t source lane. pspautotests e37443a6 tests/cpu/vfpu/nan_gen.expected records
 * 0x7f800001 for each +inf * +0 lane. XOR-sign NaNs outside those cases and output
 * underflow for vcrs.t follow the vmul rule by extension. */
static inline uint32_t sr_vfpu_bits(float x) {
    uint32_t u;
    memcpy(&u, &x, 4);
    return u;
}
static inline float sr_vfpu_from_bits(uint32_t u) {
    float x;
    memcpy(&x, &u, 4);
    return x;
}
/* PSP-VFPU-PREFIX-004. vsbz.s and vlgb.s use the raw bits even for denormals and NaNs. */
static inline void sr_vfpu_exponent(CpuState *s, uint8_t dst, uint8_t src, int vlgb) {
    float x;
    sr_vread(&x, s, &src, 1, s->vfpuCtrl[0]);
    const uint32_t u = sr_vfpu_bits(x), m = u & 0x7fffffu;
    const int e = (u >> 23) & 255;
    if (vlgb) {
        if (!e) x = sr_vfpu_from_bits(0xff800000u);
        else if (e == 255) x = sr_vfpu_from_bits((u & 0xff800000u) | ((m & 127u) << 16));
        else x = (float)(e - 127);
    } else if (e && (e != 255 || !m)) x = sr_vfpu_from_bits(0x3f800000u | m);
    sr_vfpu_zero_outside(&x, 1, s->vfpuCtrl[0], SR_VFPU_PFX_ID);
    sr_vwrite(s, &dst, &x, 1, s->vfpuCtrl[2]);
}
static inline float sr_vfpu_daz(float x) {
    const uint32_t u = sr_vfpu_bits(x);
    return (u & 0x7f800000u) == 0u ? sr_vfpu_from_bits(u & 0x80000000u) : x;
}
static inline float sr_vfpu_nan_signed(float a, float b) {
    return sr_vfpu_from_bits(0x7f800001u | ((sr_vfpu_bits(a) ^ sr_vfpu_bits(b)) & 0x80000000u));
}
static inline float sr_vfpu_add(float a, float b) {
    a = sr_vfpu_daz(a); b = sr_vfpu_daz(b);
    const float r = a + b;
    return r == r ? sr_vfpu_daz(r) : sr_vfpu_from_bits(0x7f800001u);
}
static inline float sr_vfpu_sub(float a, float b) {
    a = sr_vfpu_daz(a); b = sr_vfpu_daz(b);
    const float r = a - b;
    return r == r ? sr_vfpu_daz(r) : sr_vfpu_from_bits(0x7f800001u);
}
static inline float sr_vfpu_mul(float a, float b) {
    a = sr_vfpu_daz(a); b = sr_vfpu_daz(b);
    const float r = a * b;
    /* A product below the smallest normal is a zero before it rounds: 0x80ffffff * 0.5 is -0,
     * not -0x00800000 (pspautotests 49ed32cd tests/cpu/vfpu/fcr31.expected "vmul denorm"). */
    if ((sr_vfpu_bits(r) & 0x7fffffffu) == 0x00800000u) {
        const double exact = (double)a * (double)b;
        if (exact < 0x1p-126 && exact > -0x1p-126) return sr_vfpu_from_bits(sr_vfpu_bits(r) & 0x80000000u);
    }
    return r == r ? sr_vfpu_daz(r) : sr_vfpu_nan_signed(a, b);
}
static inline float sr_vfpu_div(float a, float b) {
    a = sr_vfpu_daz(a); b = sr_vfpu_daz(b);
    const float r = a / b;
    return r == r ? sr_vfpu_daz(r) : sr_vfpu_nan_signed(a, b);
}

/* VFPU transcendentals, exact ports of PPSSPP's table-based kernels (the PSP hardware does
 * not compute these with IEEE math). The lookup tables are loaded once from assets/vfpu/
 * (override the directory with PSP_VFPU_TABLES); the loader validates exact length, EOF,
 * SHA-256 and value-domain invariants before atomic publication (see vfpu_tables.h, #187). */
float sr_vfpu_rcp(float x);
float sr_vfpu_rsqrt(float x);
float sr_vfpu_sqrt(float x);
float sr_vfpu_asin(float x);
float sr_vfpu_log2(float x);
float sr_vfpu_sin(float x);
float sr_vfpu_cos(float x);
float sr_vfpu_exp2(float x);

/* Single-instruction VFPU interpreter (src/rt/vfpu_interp.c). Returns SR_VFPU_COMPUTE for a
 * value-producing op (compare v[]/f[] to the reference trace), SR_VFPU_STATE for a prefix,
 * control, or store op, SR_VFPU_OTHER for an instruction it cannot execute, or
 * SR_VFPU_ACCESS_REFUSED for a known VFPU load or store whose guest span is not wholly
 * readable (loads) or writable (stores): nothing was read or written and no prefix was
 * consumed. A caller stops a refused access by that name, never as a missing encoding. */
#define SR_VFPU_OTHER   0
#define SR_VFPU_COMPUTE 1
#define SR_VFPU_STATE   2
#define SR_VFPU_ACCESS_REFUSED 3
int sr_vfpu_interp(CpuState *s, uint32_t op);
/* One word of a form whose generated body models no prefix, while one is pending: the rules a PSP
 * was recorded with (PSP-VFPU-PREFIX-002) live in sr_vfpu_interp alone. */
static inline int sr_vfpu_prefixed(CpuState *s, uint32_t op) { return sr_vfpu_interp(s, op); }

/* Unverified VFPU forms in the run log (#1877; patterns generated into hle_evidence.h from
 * docs/HLE_COVERAGE.md). sr_vfpu_note_unverified is the interpreter floor's once-per-pattern
 * line for an executed VFPU load or store and returns 1 when the word is in a pattern (the
 * patterns for opcodes 0x34 and 0x3f can only come from translated code). Generated start-up
 * code passes the first word codegen translated in each pattern to
 * sr_vfpu_report_unverified_uses, which prints each pattern once. Both only log. */
typedef struct { uint32_t word; uint32_t pc; } SrVfpuUse;
extern FILE *sr_vfpu_evidence_log; /* a test seam: NULL logs to stderr */
int  sr_vfpu_note_unverified(uint32_t word, uint32_t pc);
void sr_vfpu_evidence_reset(void); /* a test seam: every pattern may be named again */
void sr_vfpu_report_unverified_uses(const SrVfpuUse *uses, uint32_t count);

/* ---- SR_NAN_TRAP: opt-in NaN/Inf origin diagnostic (issue #69) -------------
 *
 * A guest instruction that turns all-finite operands into a NaN or an Inf is the
 * place where this implementation and PSP hardware can disagree: the Allegrex
 * FPU/VFPU kernels return a finite value for arguments the host evaluates the
 * other way (0/0, rcp(0), sqrt of a negative, an overflowing intermediate), and
 * everything downstream -- here the skeletal animation math that fills the GE
 * BONE matrices -- is then finite. Under -DSR_NAN_TRAP every FPU and VFPU result
 * write, in generated code and in the interpreter alike, is followed by a check
 * that prints the first SR_NAN_TRAP_LIMIT of them (default 20) to stderr:
 *
 *   NAN_TRAP pc=0x00001234 op=add.s dst=f4 vbl=1180 in=[1,2] out=[nan]
 *   NAN_TRAP pc=0x0000123c op=vrcp.s dst=v0 vbl=1180 in=[0] out=[inf]
 *
 * The check fires only when the result is non-finite AND every input was finite,
 * so an instruction that merely propagates an existing NaN is not reported: the
 * report names the origin, not the echo. It is a diagnostic and never a semantic
 * gate -- no result is altered on any path.
 *
 * `in=` lists EVERY operand the instruction consumed, in operand order, so a
 * report can be read lane by lane: the scalar forms list their sources, the
 * lane forms list their source vectors, vmmul lists the S rows then the T rows
 * (side*side each), and vtfm/vhtfm lists the matrix lanes (side*side, row-major)
 * then the vector lanes it multiplies by. A form that reported only part of its
 * operands would classify a propagation as an origin, which is how a vtfm whose
 * vector lane already carried a NaN was once reported as the instruction that
 * made it.
 *
 * `vbl=` is the guest VBLANK counter -- the same counter the SR_GE_TRANSITION_TRACE
 * stamps as its `frame` field, so a trap record and the draw that showed its
 * effect can be placed in the same frame without inference.
 *
 * Without the define both macros expand to ((void)0): no call, no symbol, no
 * branch, no argument evaluated. tools/codegen.py only emits the checks at all
 * when it is run with --nan-trap, so a default build's generated C is unchanged
 * byte for byte. Build the two halves together: `make NAN_TRAP=1` passes
 * --nan-trap to codegen AND -DSR_NAN_TRAP to every translation unit.
 */
#ifdef SR_NAN_TRAP
#define SR_NAN_TRAP_DEFAULT_LIMIT 20
/* The guest VBLANK count, for the report's `vbl=` field. hle.c keeps this as the
 * mirror it hands to ge_set_frame(), so the number here is the same frame index
 * the SR_GE_TRANSITION_TRACE records carry. */
uint32_t sr_audio_vbl(void);
/* SR_NAN_TRAP_CONTEXT dump, registered by sr_mem_init; NULL in harnesses without a runtime. */
extern void (*sr_nan_trap_context_hook)(void);
void sr_nan_trap_note(uint32_t pc, const char *op, uint32_t fd,
                      float out, const float *in, int nin);
void sr_nan_trap_note_v(uint32_t pc, const char *op, uint32_t vd,
                        const float *out, int nout,
                        const float *in1, int nin1,
                        const float *in2, int nin2);
/* One scalar result, as a standalone statement after the destination has
 * already been written. Inputs are supplied as a braced list of values, which
 * the macro packs into a compound literal for the call; because they are read
 * after the store, only use this where the operands were sampled into locals
 * first. */
#define SR_NAN_TRAP_F(PC, OP, FD, OUT, ...) \
    sr_nan_trap_note((PC), (OP), (FD), (OUT), \
                     (const float[]){__VA_ARGS__}, \
                     (int)(sizeof((const float[]){__VA_ARGS__}) / sizeof(float)))
/* One scalar result AND its destination store, for hand-written C that has not
 * already sampled its operands. The source register indices are separate
 * parameters (one macro per source count) so the operand list cannot be split
 * across macro arguments; they are read BEFORE the store, so a destination that
 * aliases a source still reports what the instruction actually consumed. Without
 * the define these expand to the plain assignment and to nothing else, which is
 * why an untrapped interpreter object stays byte-identical. Requires the
 * CpuState pointer to be named `s`. */
#define SR_NAN_TRAP_STORE_F1(PC, OP, FD, S0, EXPR)                      \
    do {                                                                \
        const float _ntr_in[1] = { s->f[S0] };                          \
        const float _ntr_res = (EXPR);                                   \
        sr_nan_trap_note((PC), (OP), (FD), _ntr_res, _ntr_in, 1);       \
        s->f[FD] = _ntr_res;                                            \
    } while (0)
#define SR_NAN_TRAP_STORE_F2(PC, OP, FD, S0, S1, EXPR)                  \
    do {                                                                \
        const float _ntr_in[2] = { s->f[S0], s->f[S1] };                \
        const float _ntr_res = (EXPR);                                   \
        sr_nan_trap_note((PC), (OP), (FD), _ntr_res, _ntr_in, 2);       \
        s->f[FD] = _ntr_res;                                            \
    } while (0)
/* One vector result with one source vector. */
#define SR_NAN_TRAP_V(PC, OP, VD, OUT, NOUT, IN, NIN) \
    sr_nan_trap_note_v((PC), (OP), (VD), (OUT), (NOUT), (IN), (NIN), \
                       (const float *)0, 0)
/* One vector result with two source vectors (the usual binary VFPU shape). */
#define SR_NAN_TRAP_V2(PC, OP, VD, OUT, NOUT, IN1, NIN1, IN2, NIN2) \
    sr_nan_trap_note_v((PC), (OP), (VD), (OUT), (NOUT), (IN1), (NIN1), (IN2), (NIN2))
#else
#define SR_NAN_TRAP_F(PC, OP, FD, OUT, ...) ((void)0)
#define SR_NAN_TRAP_STORE_F1(PC, OP, FD, S0, EXPR) s->f[FD] = (EXPR)
#define SR_NAN_TRAP_STORE_F2(PC, OP, FD, S0, S1, EXPR) s->f[FD] = (EXPR)
#define SR_NAN_TRAP_V(PC, OP, VD, OUT, NOUT, IN, NIN) ((void)0)
#define SR_NAN_TRAP_V2(PC, OP, VD, OUT, NOUT, IN1, NIN1, IN2, NIN2) ((void)0)
#endif

/* Codegen tags a per-instruction VFPU fallback address and sends it through dispatch().
 * The tag is outside the PSP physical arena; dispatch reads the original word at the low
 * address and invokes sr_vfpu_interp without changing CpuState's ABI/layout. */
#define SR_DISPATCH_VFPU_TAG  0x40000000u
#define SR_DISPATCH_VFPU_MASK 0xFC000000u

/* Dispatch: guest address -> native recompiled function (section 7). Computed jumps/calls go
 * through here; an AOT miss may execute only inside an explicitly registered executable span,
 * and unsupported/unowned targets terminate rather than fabricating guest completion. */
typedef void (*RecompFn)(CpuState *);
void     sr_register(uint32_t addr, RecompFn fn);
uint32_t sr_register_count(void);  /* number of sr_register() calls performed so far */
/* Returns a registered body only when the same PC has complete four-byte
 * executable ownership. Interpreter-readable bytes are required only to
 * interpret; entering the translated body does not re-read them. This static
 * first slice does not yet provide content guards: sr_lookup stays structural
 * (and hot-path cheap) by design. Opt-in content checking lives separately
 * in src/rt/stale_code.h (SR_STALE_DETECT, checked at cache-invalidate time,
 * never on this path), so enabling detection cannot slow dispatch itself. */
RecompFn sr_lookup(uint32_t addr);
/* The generation of the tables sr_lookup reads (#3986). Every change that can take away or
 * replace a body it found calls sr_code_tables_changed, which advances it, so a body cached
 * under an older generation is never returned again: a registration (sr_register, which may
 * replace a body), a span reset (sr_exec_span_reset), and a runtime-placed module bound,
 * unbound or reset (its binding takes its range from every static body). Registering a span
 * only adds ownership, and sr_lookup caches only bodies it found, so it advances nothing.
 * Defined in guest_interp.c. */
extern atomic_int_least32_t sr_code_generation;
void sr_code_tables_changed(void);

/* Guest function names from tools/codegen.py --symbol-map (names and addresses only). The
 * generated sr_register_all() hands over one table sorted by address; size 0 means only the
 * start address is named. A build without a map registers nothing, so every lookup is NULL
 * and every report prints exactly what it printed before. */
typedef struct SrGuestSymbol {
    uint32_t addr;
    uint32_t size;
    const char *name;
} SrGuestSymbol;
void sr_guest_symbols_register(const SrGuestSymbol *table, uint32_t count);
/* The registered symbol naming pc, or NULL. */
const SrGuestSymbol *sr_guest_symbol_at(uint32_t pc);
/* "name" or "name+0x<offset>" for pc in buf, or "" when no symbol names it. */
const char *sr_guest_symbol_label(uint32_t pc, char *buf, size_t len);

/* The entry of a sorted table whose start is pc, or whose nonzero size covers pc. */
static inline const SrGuestSymbol *sr_guest_symbol_find(const SrGuestSymbol *table,
                                                        uint32_t count, uint32_t pc) {
    uint32_t lo = 0u, hi = count;  /* first entry whose start is above pc */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (table[mid].addr <= pc) lo = mid + 1u;
        else hi = mid;
    }
    if (lo == 0u) return NULL;
    const SrGuestSymbol *sym = &table[lo - 1u];
    return pc == sym->addr || pc - sym->addr < sym->size ? sym : NULL;
}

/* sr_guest_symbol_label's text for a symbol found for pc (NULL gives ""). */
static inline const char *sr_guest_symbol_format(const SrGuestSymbol *sym, uint32_t pc,
                                                 char *buf, size_t len) {
    if (len == 0u) return "";
    buf[0] = '\0';
    if (!sym) return buf;
    if (pc == sym->addr) snprintf(buf, len, "%s", sym->name);
    else snprintf(buf, len, "%s+0x%" PRIx32, sym->name, pc - sym->addr);
    return buf;
}

/* Codegen registers exact analyzer-owned, end-exclusive executable spans before
 * guest execution. Mapped RAM alone never grants interpreter fetch authority.
 * Registration validates structural ownership (alignment, non-empty extent) and
 * deliberately does not require the flat arena to back the span: extra modules
 * are translated at build time and their load addresses need not be guest-RAM
 * resident. Interpreting a span's bytes additionally requires them to be
 * readable, enforced fail-closed at fetch time. */
#define SR_HAS_EXEC_SPAN_REGISTRY 1
void     sr_exec_span_reset(void);
int      sr_exec_span_register(uint32_t start, uint32_t end);
int      sr_exec_span_owns_fetch(uint32_t pc);
/* The static spans only, with no runtime-module authority query: for a caller that
 * has already found pc outside every bound module image. */
int      sr_exec_span_owns_static_fetch(uint32_t pc);
/* Whether any byte of [addr, addr + size) is translated code, a bound module's included: what a
 * writer of guest memory asks before it writes (src/rt/cheats.h). */
int      sr_exec_span_overlaps(uint32_t addr, uint32_t size);

/* ---- Runtime-placed guest modules (issue #704) -------------------------------
 * A guest module translated with `tools/codegen.py --extra-elf=<module>@runtime` is
 * position independent: its generated code names every guest address of its own
 * image as `*code->base + <link address>`. An instruction whose 16-bit immediate the
 * module loader relocates (tools/prx_reloc_model.py identifies them) reads that
 * immediate from the loaded image itself, so the translation agrees with the runtime
 * loader by construction; a relocated jump is translated to its link-space target,
 * which the loader moves by exactly the base (tools/test_prx_reloc_model.py pins the
 * model to src/rt/prx_loader.c). The loader checks the module file's identity against
 * the descriptor before laying it out. Nothing of the module is registered at startup
 * beyond this descriptor. When the game loads the module, the runtime lays the image
 * out wherever the guest allocator placed it and binds the descriptor at that base;
 * from then until the module is unloaded, the image's range dispatches to the
 * module's functions and grants executable authority to its analyzer-owned spans,
 * and to nothing else. Unbinding retires both, so a later module placed at the same
 * addresses never meets this module's translations.
 *
 * Link space: a relocatable module's link addresses are its ELF addresses with the
 * image laid out at base 0, and a guest address is base + link address. A
 * fixed-address module (ELF type 2) links at its absolute addresses and binds only
 * at base 0. Implemented in src/rt/guest_interp.c beside the span registry above,
 * which owns executable authority. */
typedef struct SrModuleFunc {
    uint32_t offset;   /* link address of the function's entry */
    uint32_t nwords;   /* contiguous translated words from the entry (stale tracking) */
    RecompFn fn;
} SrModuleFunc;

typedef struct SrModuleSpan {
    uint32_t start;    /* end-exclusive link-space executable span */
    uint32_t end;
} SrModuleSpan;

/* Capture limits only. These spans grant no execution authority. */
void sr_code_capture_slots_register(const SrModuleSpan *slots, uint32_t count);

/* A variable a module imports from another module's library, and the words its loader
 * patches with the variable's address (tools/imports.py variable_imports). kind is the PSP
 * reference type: 2 the whole word, 5 a HI16 immediate, 6 a LO16 immediate. The sites are in
 * reference-list order: the patching of a HI16 run reads the LO16 entry that follows it. A
 * runtime-placed module's sites are link addresses (the bind adds its base); the main
 * image's are absolute. Generated code reads every HI16/LO16 site's immediate from memory, so
 * the patched value reaches it (sr_var_import_*, src/rt/hle.c). */
typedef struct SrVarImportRef {
    uint32_t site;
    uint32_t kind;
} SrVarImportRef;

typedef struct SrVarImport {
    const char *library;
    uint32_t nid;
    const SrVarImportRef *refs;
    uint32_t nrefs;
} SrVarImport;

typedef struct SrModuleCode {
    const char *name;                 /* module file name, as the title manifest names it */
    uint32_t file_size;               /* identity of the exact bytes that were translated */
    const char *file_sha256;          /* lowercase hex SHA-256 of those bytes */
    uint32_t link_low;                /* image extent in link space: [link_low, link_high) */
    uint32_t link_high;
    uint32_t alignment;               /* largest PT_LOAD alignment */
    uint32_t relocatable;             /* 1: any base; 0: fixed-address image, base 0 only */
    const char *unsupported_reason;   /* non-NULL: the build could not translate it */
    uint32_t *base;                   /* the generated code's base variable */
    const SrModuleFunc *funcs;        /* sorted by offset */
    uint32_t nfuncs;
    const SrModuleSpan *spans;
    uint32_t nspans;
    /* Non-zero: a code overlay the game copies into memory itself (tools/analyze.py: MWo3,
     * or ELF type 0xFFA8). It is bound, at its link address, when the guest invalidates the instruction
     * cache over it and these leading bytes of the file (header and text) are in memory,
     * and unbound when they no longer are. sceKernelLoadModule never binds it. */
    uint32_t overlay_check_len;
    uint64_t overlay_check_fnv1a64;
    /* The variables the module imports, linked when it loads and its exporter is loaded. */
    const SrVarImport *var_imports;
    uint32_t nvar_imports;
    /* Non-NULL: the overlay check covers these link ranges, in order (overlay_check_len
     * bytes in all), instead of the leading bytes. A fixed-address ELF overlay (ELF type
     * 0xFFA8) mixes code and data in one segment, so every word of its translated code,
     * and only that, identifies it (tools/codegen.py translate_runtime_module). */
    const SrModuleSpan *overlay_check_spans;
    uint32_t noverlay_check_spans;
    uint32_t is_capture;              /* A recording owns only its translated spans. */
} SrModuleCode;

typedef enum SrModuleBindResult {
    SR_MODULE_BIND_OK = 0,
    SR_MODULE_BIND_UNSUPPORTED,           /* code->unsupported_reason is set */
    SR_MODULE_BIND_ALREADY_BOUND,         /* bound, and it cannot have another image now */
    SR_MODULE_BIND_BAD_BASE,              /* fixed image off its link address, or range overflow */
    SR_MODULE_BIND_OVERLAP,               /* another bound image owns part of the range */
    SR_MODULE_BIND_IMAGE_UNREADABLE,      /* the image range is not guest memory */
    SR_MODULE_BIND_TABLE_FULL
} SrModuleBindResult;

typedef struct SrModuleBindDetail {
    uint32_t address;    /* the conflicting or unreadable address */
} SrModuleBindDetail;

#define SR_MODULE_CODE_MAX_BOUND 64u

void sr_module_code_register(const SrModuleCode *code);   /* from generated sr_register_all() */
/* An enhancement build's rewritten disc file (docs/ENHANCEMENT_CONTRACT.md section 9.6), from
 * generated sr_register_all() while SR_EXPERIMENTAL_60HZ=1. Returns 0 when it cannot be held. */
int sr_enhancement_file_register(const char *disc_path, const uint8_t stock_sha256[32],
                                 const uint8_t *data, uint32_t size);
/* A sparse patch of one disc file (docs/ENHANCEMENT_CONTRACT.md section 9.6.1): replacement
 * bytes at offsets of the stock file, whose length stays. The idea of ranges over a digest-checked
 * stock file was reported from pataport (#3392); this is the project's own implementation. */
typedef struct {
    uint32_t offset, size;
    const uint8_t *bytes;
} SrFilePatchRange;
typedef struct {
    const char *package_id, *file_id;
    const char *disc_path;            /* from the disc's root: "PSP_GAME/USRDIR/..." */
    uint32_t stock_size;
    uint8_t stock_sha256[32];         /* the whole stock file */
    uint8_t patched_sha256[32];       /* the whole file with the ranges laid over it */
    const SrFilePatchRange *ranges;   /* in rising offset order, none overlapping */
    uint32_t range_count;
} SrFilePatch;
/* From generated sr_register_all(). The patch is kept by address and changes nothing by itself.
 * Returns 0, and names the reason on stderr, for one that cannot be held. */
int sr_file_patch_register(const SrFilePatch *patch);
/* The driver, once, after sr_register_all() and before any guest instruction. With `wanted`
 * (files=patch, ace.h) every registered file is found on the disc image, checked against both
 * digests and laid over the image's reads, all or none. Returns the files patched (0 with
 * nothing registered or not wanted), or -1 after naming what failed: the run must stop. */
int sr_file_patches_start(int wanted);
/* An enhancement build's logic-update counter, registered while SR_EXPERIMENTAL_60HZ=1, and
 * whether that logic has stayed under 60 updates/s long enough to report (section 9.5).
 * sr_enhancement_logic_slowed() may be called from the presenter thread. */
void sr_enhancement_register_updates(const volatile uint32_t *counter);
/* A vblank_wait_test_first site (docs/ENHANCEMENT_CONTRACT.md section 9.2), from generated code at
 * the site's jal to sceDisplayWaitVblankStart, after its delay slot, while SR_EXPERIMENTAL_60HZ=1 and
 * the wait loop's VBLANK counter already passes its compare (src/rt/hle_display.c). Nonzero when waits
 * are permitted: the call is then skipped, the thread blocks for 1 us as nk_ace_load_skip_wait's skip
 * does (so ready threads of any priority run) and $v0 = 0. Where waits are not permitted it returns
 * 0, so the stock call runs and returns CAN_NOT_WAIT. site and pc are the site's id and its jal. */
int sr_enhancement_wait_skip(CpuState *s, const char *site, uint32_t pc);
/* From generated sr_register_all() once, before the package's data is applied, when a timing
 * package (category timing_frame_presentation) is built in and SR_EXPERIMENTAL_60HZ=1 turns it on
 * (#3946). It sets g_timing_package_on (ace.h), stamps the flight bundle's runtime.enhancements
 * with "timing": "<package_id>" and writes BOOT_EVENT phase=timing_active package=<package_id>,
 * so evidence policy sees the rewritten logic whether or not the launch line asks for Ace and
 * whether or not the build records its timing identity. package_id is the package's validated id. */
void sr_timing_package_activate(const char *package_id);
/* From generated code at the update boundary, right after the count advances (section 9.5), only
 * while SR_EXPERIMENTAL_60HZ=1. Unless the run's SR_ACE line asks for pad=late it returns at
 * once. With pad=late it measures the update and may hold the calling thread in a delay until shortly before the
 * next VBLANK deadline and then refresh the newest pad sample the guest has not read
 * (docs/ENHANCEMENT_CONTRACT.md section 11.3.9). */
void sr_enhancement_update_begin(void);
/* From each display wait a thread reaches, before it blocks (sched_vblank_block), where it returns
 * at once (sched_wait_vblank in the VBLANK interval, sched_wait_vblank_cb met by a callback) and
 * where the runtime skips it (sr_enhancement_wait_skip, nk_ace_load_skip_wait) or rejects the
 * flip wait (h_DisplayWaitVblankStart returning CAN_NOT_WAIT): the update's work
 * is done if it is the thread that passed the boundary. Only the first call per update counts. */
void sr_enhancement_update_waits(void);
/* A gated call with runs_on_press (section 9.2). The pad code calls the first when a guest read,
 * peek or latch call is handed a button that was up in the sample handed before. The second, from
 * generated code at the site, is nonzero when that happened since the current logic update began:
 * a title that computes its button edges once per update shows a press in that update only, so the
 * site makes its call in it even when the gate would skip it. Neither changes anything the guest
 * reads. */
void sr_enhancement_pad_press_handed(void);
int sr_enhancement_pad_press(void);
int sr_enhancement_logic_slowed(unsigned *rate);
/* A clip_x_widen site (section 10.8), from generated code right after the call at the site
 * returns: the guest pointer `base` plus each of the `count` offsets addresses a column-major 4x4
 * float clip matrix, and its x output row (elements 0, 4, 8, 12) is scaled by 480 / (480 + 2 * wing),
 * so a title's own visibility test accepts the same extra width the Widescreen wings draw. It does
 * nothing while Widescreen is off (wing 0) or the run's cull key is off, so the guest sees its stock
 * matrices; a matrix outside guest RAM is reported once on stderr and left alone. A matrix whose x
 * row still holds the words this function wrote is not scaled again, so a title that does not rebuild
 * a matrix at every call cannot be scaled twice; the call at the site must leave each listed matrix
 * describing the camera it was built for (rewritten, or unchanged since the last call). */
void sr_enhancement_widen_clip_x(uint32_t base, const uint32_t *offsets, uint32_t count);
/* A vblank_wait_skip site of a package's Ace load part (section 9.8), from generated code at the
 * site's jal to sceDisplayWaitVblankStart, after its delay slot (src/rt/hle_display.c): nonzero
 * only while the run's Ace line carries load=fast (nk_ace_load_fast(), src/rt/ace.c, which counts
 * each skip) and waits are permitted, and then that call is skipped, the thread blocks for 1 us
 * (sceKernelDelayThread(1)'s delay wait, so threads of any priority run) and $v0 = 0. Where waits are
 * not permitted it returns 0, so the stock call runs and returns CAN_NOT_WAIT. Never gated by
 * SR_EXPERIMENTAL_60HZ. site and pc are the site's id and its jal's address. It stops skipping
 * for the rest of the run once a skip has happened in ACE_LOAD_PACING_UPDATES (src/rt/ace.h)
 * logic updates in a row, as counted by nk_ace_load_update(). */
int nk_ace_load_skip_wait(CpuState *s, const char *site, uint32_t pc);
/* One logic update begins: generated code calls it at the package's update_boundary, ungated,
 * when the package has an Ace load part (src/rt/ace.c; contract 11.3.10). It only feeds the load
 * part's pacing guard and does nothing unless the run's load=fast is in effect. */
void nk_ace_load_update(void);

/* The kernel's record of the main module, emitted by tools/codegen.py from the ELF (PT_LOAD
 * segments, SceModuleInfo, section or program headers, and the syslib's
 * module_start_thread_parameter). Field meanings follow uOFW's SceModule / SceKernelModuleInfo;
 * addresses are final guest addresses. A build whose ELF has no SceModuleInfo emits none. */
typedef struct SrMainModuleRecord {
    uint32_t nsegment;                    /* PT_LOAD segments, at most 4 */
    uint32_t segment_addr[4];
    uint32_t segment_size[4];             /* p_memsz */
    uint32_t entry_addr;
    uint32_t gp_value;                    /* SceModuleInfo gp */
    uint32_t text_addr;                   /* first PT_LOAD address */
    uint32_t text_size, data_size, bss_size;
    uint32_t attribute;                   /* SceModuleInfo modAttribute */
    uint8_t  version[2];                  /* modVersion: [0] minor, [1] major */
    uint8_t  name[27];                    /* modName, NUL padded (SCE_MODULE_NAME_LEN) */
    uint32_t has_start_thread_param;      /* 1 when module_start_thread_parameter is declared */
    uint32_t start_thread_priority;
    uint32_t start_thread_stack_size;
    uint32_t start_thread_attr;
} SrMainModuleRecord;
void sr_main_module_register(const SrMainModuleRecord *record);  /* from generated sr_register_all() */
/* The main image's variable imports (absolute sites), from generated sr_register_all(). They
 * link as their exporters load (src/rt/hle.c). */
void sr_main_var_imports_register(const SrVarImport *imports, uint32_t count);
/* A variable the main image exports: importers link to it from boot. */
typedef struct SrVarExportDecl {
    const char *library;
    uint32_t nid;
    uint32_t addr;
} SrVarExportDecl;
void sr_main_var_exports_register(const SrVarExportDecl *exports, uint32_t count);
/* A function the main image exports. The table is sorted by NID, unique, and outlives the run:
 * the executable is started before any module, so importers link to these from boot. */
typedef struct SrMainFuncExport {
    uint32_t nid;
    uint32_t addr;
} SrMainFuncExport;
void sr_main_func_exports_register(const SrMainFuncExport *exports, uint32_t count);
/* The variable imports of a module translated at a fixed base (absolute sites), keyed by its
 * file name; they link when that module loads and unlink when it unloads. */
void sr_fixed_var_imports_register(const char *module, const SrVarImport *imports,
                                   uint32_t count);
const SrModuleCode *sr_module_code_find(const char *name); /* case-insensitive file name */
unsigned sr_module_code_count(void);
const SrModuleCode *sr_module_code_at(unsigned index);
/* Identity digest of a module file: lowercase hex SHA-256, as tools/codegen.py records it. */
void sr_module_code_sha256(const void *bytes, size_t size, char out[65]);
/* FNV-1a, 64-bit: the digest of an overlay's leading bytes in guest memory, which is checked
 * on every instruction-cache invalidate that reaches it. It says whether the overlay is
 * present, not whose file it is. */
uint64_t sr_module_code_fnv1a64(const void *bytes, size_t size);
const char *sr_module_bind_result_name(SrModuleBindResult result);
/* Bind `code` with its image already laid out in guest memory at `base`. A relocatable module
 * the game loads again while it is loaded binds once for each image. */
SrModuleBindResult sr_module_code_bind(const SrModuleCode *code, uint32_t base,
                                       SrModuleBindDetail *detail);
/* Whether `code` can have another image now: it is not bound, or it is relocatable and
 * SR_MODULE_SHARED_MAX leaves room for one more module loaded twice. */
int  sr_module_code_admits_image(const SrModuleCode *code);
/* Unbind the image bound at `base`; the module's other images stay bound. */
void sr_module_code_unbind_at(const SrModuleCode *code, uint32_t base);
/* The same for a module with one image: a code overlay, which never has two. */
void sr_module_code_unbind(const SrModuleCode *code);
/* Whether the module has an image, and the base of the one bound in the lowest slot. */
int  sr_module_code_is_bound(const SrModuleCode *code, uint32_t *base_out);

/* ---- Several images of one translation (#3974) -----------------------------
 * A PSP loads a module that is loaded already a second time, as a new module with an image of
 * its own. The bodies of a translation name every address of their image through one variable,
 * *code->base, so it can name one image at a time. With one image it never changes. From the
 * second one on it belongs to the running guest thread, as its return records do:
 *  - whatever enters a body from outside its module names the image that holds the body's
 *    address, and gives the caller's back when the body returns: the dispatcher's native call,
 *    a tail drain and an import linked to a module's export. A direct call between two bodies
 *    stays in one module, so in one image;
 *  - sr_aot_return_boundary_stack_swap, which the scheduler calls around every switch of guest
 *    threads, swaps the variable's value too.
 * A run that never loads a module twice pays a test of sr_module_shared_count for each entry and
 * thread switch, and a test of the saved pointer for each return. */
#define SR_MODULE_SHARED_MAX 16u
/* Modules that have had two images at once in this run. A module stays counted after it is back
 * to one image or none, because a thread may still hold the base of an image that is gone. */
extern uint32_t sr_module_shared_count;
/* The first of them, or NULL. */
const SrModuleCode *sr_module_shared_first(void);
/* The base variables of those modules, for a guest thread that is switched out. `count` is how
 * many there were then: a thread switched out before a module's second load ran with its first
 * image's base. */
typedef struct SrModuleBases {
    uint32_t count;
    uint32_t base[SR_MODULE_SHARED_MAX];
} SrModuleBases;
void sr_module_bases_swap(SrModuleBases *other);
/* What sr_module_leave gives back; NULL when the entry changed nothing. */
typedef struct SrModuleEntry {
    uint32_t *base;
    uint32_t outer;
} SrModuleEntry;
SrModuleEntry sr_module_enter_shared(uint32_t target);
/* Inlined at -O0 too, the runtime's default: every dispatch passes through both. */
static inline __attribute__((always_inline)) SrModuleEntry sr_module_enter(uint32_t target) {
    SrModuleEntry entry = {NULL, 0u};
    if (__builtin_expect(sr_module_shared_count != 0u, 0)) entry = sr_module_enter_shared(target);
    return entry;
}
static inline __attribute__((always_inline)) void sr_module_leave(SrModuleEntry entry) {
    if (__builtin_expect(entry.base != NULL, 0)) *entry.base = entry.outer;
}
/* Dispatch: the native body for pc when a bound image owns pc. *in_bound_image is set
 * whenever pc lies in a bound image, so the caller treats that image as the only
 * authority for its range even when no body exists there. */
RecompFn sr_module_code_lookup(uint32_t pc, int *in_bound_image);
/* Fetch authority: -1 when no bound image owns pc, else 1/0 for whether one of the
 * owning image's executable spans covers pc's complete fetch slot. */
int  sr_module_code_fetch_authority(uint32_t pc);
/* Link ranges a module's analysis withdrew as non-code (tools/analyze.py, "Non-code in an
 * image without relocation evidence"): words of its code section that only seeds running into
 * reserved encodings reached. They lie outside the module's spans, so neither a body nor the
 * interpreter runs them. The generated sr_register_all() registers one record per module that
 * has such ranges, after the module itself; `entries` and `words` count the withdrawn seeds
 * and words, for a reader of the generated code (the runtime reads neither). The registry
 * lasts until sr_module_code_reset(), like the module registry. */
typedef struct SrModuleNonCode {
    const SrModuleCode *code;
    const SrModuleSpan *spans;
    uint32_t nspans;
    uint32_t entries;
    uint32_t words;
} SrModuleNonCode;
void sr_module_code_non_code_register(const SrModuleNonCode *record);
/* 1 when `pc` lies in a non-code range of a bound module, with the module's name and the link
 * address; 0 otherwise. A transfer that stops there names it (dispatch_run_interp). */
int  sr_module_code_non_code(uint32_t pc, const char **name_out, uint32_t *link_out);
/* The functions of a module that a --state-resume build can enter in their middle (#2172), by
 * link address, in order. The generated sr_register_all() registers one record per module that
 * has any, after the module itself; it lasts until sr_module_code_reset(). */
typedef struct SrModuleResume {
    const SrModuleCode *code;
    const uint32_t *offsets;
    uint32_t count;
} SrModuleResume;
void sr_module_code_resume_register(const SrModuleResume *record);
/* 1 when `body` is such a function of a bound module. */
int  sr_module_code_resumable(uint32_t body);
/* 1 when a bound image covers pc and that image is the translation of code captures (#1933):
 * tools/code_capture.py names each such image code_capture_<load>_<fnv1a64>. */
int  sr_module_code_capture_covers(uint32_t pc);
void sr_module_code_reset(void);   /* drop every registration and binding (fixtures) */
/* Instruction-cache maintenance over guest [lo, hi): unbind each code overlay there whose
 * identifying bytes are no longer in memory, then bind each one whose bytes are. Returns
 * the number of bindings changed. */
uint32_t sr_module_code_sync_overlays(uint32_t lo, uint32_t hi);

#if defined(SR_STACK_CENSUS_ENABLED)
/* Opt-in dynamic check of guest stack preservation at generated callable
 * boundaries. Codegen supplies its sorted set of wrapped callable entries and
 * the count of callable bodies it left unwrapped (a body that loads $sp owns
 * its exit $sp, so no wrapper can check it); a nonzero unwrapped count keeps
 * the census PARTIAL. Resume entries share an existing callable frame and are
 * deliberately not counted. */
typedef enum SrStackCensusStatus {
    SR_STACK_CENSUS_NOT_OBSERVED = 0,
    SR_STACK_CENSUS_COMPLETE = 1,
    SR_STACK_CENSUS_PARTIAL = 2,
    SR_STACK_CENSUS_FAILED = 3
} SrStackCensusStatus;
typedef struct SrStackCensusSummary {
    SrStackCensusStatus status;
    uint32_t unobserved;
    int unobserved_known;
    uint32_t unwrapped;
    uint64_t entries;
    uint64_t returns;
    uint64_t excluded;
    uint64_t unexpected;
    uint64_t mismatches;
    uint32_t first_mismatch_entry;
    uint32_t first_mismatch_expected_sp;
    uint32_t first_mismatch_actual_sp;
    uint32_t first_mismatch_flow;
    int has_mismatch;
} SrStackCensusSummary;
void sr_stack_census_begin(const uint32_t *expected_entries, uint32_t expected_count,
                           uint32_t unwrapped_count);
void sr_stack_census_enter(uint32_t entry);
void sr_stack_census_exit(uint32_t entry, uint32_t expected_sp,
                          uint32_t actual_sp, uint32_t flow_kind);
void sr_stack_census_snapshot(SrStackCensusSummary *summary);
SrStackCensusStatus sr_stack_census_status(void);
void sr_stack_census_report(void);
#endif

#define SR_HAS_GUEST_CALL_BOUNDARY 1
void     dispatch(CpuState *s, uint32_t target);  /* TAIL/no native resume boundary */
int      dispatch_call_try(CpuState *s, uint32_t target, uint32_t resume_pc);
void     dispatch_call(CpuState *s, uint32_t target, uint32_t resume_pc);
/* A generated linked call to a target with no direct body: dispatch_call inside the
 * call's own return boundary, as a direct call has. Returns 1 when the caller must
 * return without running its continuation (sr_aot_return_boundary_end). */
int      dispatch_call_checked(CpuState *s, uint32_t target, uint32_t resume_pc);
/* The same from a state-resumable body (codegen.py --state-resume, #2172): the call's record also
 * names the calling body and its entry $sp, and the dispatcher adds the callee once it enters a
 * translated one, so a thread waiting under the call can be described. */
int      dispatch_call_checked_at(CpuState *s, uint32_t target, uint32_t resume_pc,
                                  uint32_t caller_body, uint32_t caller_sp);
/* Such a call of a restored thread: the callee goes on from its resume point, then the rest of the
 * dispatch and the end check. */
int      dispatch_call_resumed(CpuState *s, uint32_t resume_pc);
/* The interpreter's linked call (guest_interp.c): 1 when the COSIM guest lane refused an
 * import under it, or the call ended in a fatal flow, and the interpreter must return with
 * that flow; 2 when `checked` and the call returned past the interpreter's run, whose frames
 * the unwind abandoned (the interpreter returns at once, running nothing more); else 0
 * (#2196). `checked` is the interpreter's word that its own invoker honours such an unwind:
 * the run is a TAIL step or a call a checked generated site began. */
int      dispatch_call_interp(CpuState *s, uint32_t target, uint32_t resume_pc, int checked);
/* Set only by the COSIM guest lane (domain_mode.c): its refused import unwinds through
 * dispatch_call_checked, dispatch_call_continue, dispatch_call_interp, dispatch_tail_step
 * and dispatch instead of ending the run. */
extern volatile int sr_dispatch_unwind_requested;
/* The COSIM guest lane's import refusal (recomp.c, #2201): 1 when the lane holds and the
 * import `nid` was refused (fatal flow and the unwind flag set), else 0 and nothing changes. */
int      sr_guest_lane_refuse_import(CpuState *s, uint32_t nid);

/* A computed jr/jalr whose target register holds 0 is a null code pointer (#1375): report
 * it and stop the run. Generated code tests the latched target before the transfer's link
 * write and delay slot, so a static transfer to offset 0 of a zero-based image (a direct
 * call, a branch, the module entry) is never mistaken for one. */
__attribute__((noreturn, cold)) void sr_null_code_pointer(CpuState *s, uint32_t transfer_pc);
#define SR_CODE_POINTER(s, target, transfer_pc) do { \
    if (__builtin_expect((target) == 0u, 0)) sr_null_code_pointer((s), (transfer_pc)); \
} while (0)
/* A generated `jr $ra` whose $ra holds 0 (SR_AOT_RETURN_CAPTURE): the same null code pointer,
 * reported without the transfer's address, which the capture site does not carry. */
__attribute__((noreturn, cold)) void sr_null_return_address(CpuState *s);
/* A thread entry or callback function the guest handed the kernel as 0 (#1375), stopped
 * before the entry's first instruction. `owner` names the entry kind. */
__attribute__((noreturn, cold)) void sr_null_code_entry(CpuState *s, const char *owner);

/* The return address the host hands a guest entry (#1375): a thread entry, a callback, an
 * interrupt or GE handler, the boot entry. It is never 0, which is a null code pointer on
 * every image (address 0 is a zero-based image's offset-0 function). It is word-aligned and
 * outside the VFPU fallback tag window, and its SR_PHYS form 0x1FFFFFF0 lies outside the
 * guest arena, so no dispatch normalization can map it onto code; on the PSP it is a
 * kernel-segment address that user code cannot fetch. The host enters the guest by
 * dispatch_from_host, a linked call whose resume PC is this value, so a guest `jr $ra` to it
 * is that call's return in both tiers. */
#define SR_HOST_RETURN_PC 0xFFFFFFF0u
void     dispatch_from_host(CpuState *s, uint32_t entry);

/* AOT `jr $ra` returns are structural host returns, so a linked call needs a
 * small host-side boundary to compare the guest target latched at `jr` with the
 * caller's explicit resume PC. This state is separate from CpuState: it is not
 * guest architecture and does not change the generated CpuState ABI. */
typedef struct SrAotReturnBoundary {
    struct SrPcRead *pc_reads; /* unchecked calls only, for rejection (#6332) */
    CpuState *state;
    uint32_t resume_pc;
    uint32_t has_resume_pc;
    uint32_t left_sp;          /* with SR_BOUNDARY_SP_OUT: where $sp was when it left the call's frame;
                                * with SR_BOUNDARY_SP_RETURNED: the guest's $sp at the return */
    uint64_t observed_target;  /* bit 32 marks a captured target, including target 0 */
    uint32_t call_sp;          /* guest $sp at the call, after its delay slot: the callee's entry $sp */
    uint32_t dispatch_owned;   /* begun by dispatch_call_aot, whose caller ignores the end result */
    uint32_t unwinding;        /* abandoned by a guest return to an enclosing linked call */
    uint32_t resume_sp;        /* unwinding 3: the guest $sp a longjmp restored, reapplied
                                * after the abandoned bodies' host returns */
    /* What a direct save state needs to rebuild this call's host frames (#2172; "Resume at a
     * PC" in docs/ARCHITECTURE.md). Each group holds only while its flag is set. */
    uint32_t flags;            /* SR_BOUNDARY_* */
    uint32_t callee;           /* SR_BOUNDARY_CALLEE: the entry address the call entered */
    uint32_t caller_body;      /* SR_BOUNDARY_SITE: the entry address of the calling body, */
    uint32_t caller_sp;        /*   and that body's entry $sp (its _sp_entry) */
    uint32_t park_body;        /* SR_BOUNDARY_PARKED: the body parked under this call, */
    uint32_t park_pc;          /*   the PC it continues at, */
    uint32_t park_sp;          /*   its entry $sp, */
    uint32_t park_kind;        /*   and which resume point that PC names (SR_RESUME_POINT_*) */
    uint32_t tail_sp;          /* SR_BOUNDARY_TAIL: the callee's entry $sp (the call's is call_sp), */
    uint32_t tail_chain;       /*   and the chain so far, as in SrResumeFrame */
    uint32_t tail_restore_sp;
    uint32_t tail_release_sp;
    uint32_t tail_step;        /* SR_BOUNDARY_COMPUTED: the step's own chain, as in SrResumeFrame */
    uint32_t tail_step_restore_sp;
    uint32_t tail_step_release_sp;
} SrAotReturnBoundary;

#define SR_BOUNDARY_CALLEE 0x1u /* the dispatcher or a generated call site named the callee */
#define SR_BOUNDARY_SITE   0x2u /* begun at a direct call site of a state-resumable body */
/* The body under this call is inside sr_yield and has named the point it continues at. That
 * is not yet a parked thread: sr_yield services interrupts and callbacks and decides whether
 * to switch while this is set. The thread is parked once sr_yield's own switch has switched
 * it out, which the scheduler knows (sched_resume_describe). */
#define SR_BOUNDARY_PARKED 0x4u
/* The host entry's first dispatch entered the callee. Not set when the interpreter ran first
 * and handed the call's frame on (dispatch_call_continue), nor when the call was dispatched
 * again for flow its code raised: the frames below then hold what the call still owes. */
#define SR_BOUNDARY_HOST_ENTRY 0x8u
/* The callee is not the body the call entered but one its tail chain reached, which the call's own
 * drain is running (sr_tail_drain_run). The four tail fields are what that drain holds. */
#define SR_BOUNDARY_TAIL 0x10u
/* That drain is dispatching a computed target. The callee is named once the dispatcher enters a
 * translated body; an interpreted one, or a dispatch for flow the body raised, takes the mark back. */
#define SR_BOUNDARY_COMPUTED 0x20u
/* The callee is a body the interpreter runs, and not SR_BOUNDARY_CALLEE: a thread switched out in it (at an
 * import, or at a loop's edge) has the interpreter's own frame on the host stack, which nothing describes.
 * Only a refusal's text reads this. */
#define SR_BOUNDARY_INTERPRETED 0x40u
#define SR_BOUNDARY_RESUMING 0x80u  /* Load under a resumed guest stack */
#define SR_BOUNDARY_SP_OUT 0x100u     /* $sp is on another stack; the frame's bottom is left_sp */
#define SR_BOUNDARY_SP_HANDED 0x200u  /* a stack switch crossed a tail transfer */
#define SR_BOUNDARY_SP_OWED 0x1000u   /* a tail transfer still owed the frame's restore */
#define SR_BOUNDARY_SP_SPLIT 0x400u   /* another piece than the one that left came back, now or earlier */
#define SR_BOUNDARY_SP_RETURNED 0x800u /* such a call's last piece returned; left_sp is the guest's $sp there */

/* Inline calls keep the image live without becoming native resume points. */
typedef struct {
    struct { uint32_t pc, sp; size_t previous; } *links;   /* where each returns to, and $sp there */
    size_t count, capacity;
} SrInlineCalls;
extern SrInlineCalls sr_inline_calls;

/* The active AOT return stack follows the running guest fiber. Each TCB owns
 * one descriptor; sched_run swaps it with the active descriptor around every
 * guest-fiber switch. Storage grows only when a new high-water depth is reached,
 * never once per generated call. */
typedef struct {
    SrAotReturnBoundary *boundaries;
    size_t depth;
    size_t capacity;
    size_t floor;
    SrAotReturnBoundary *top;
    size_t drains_live;        /* tail drains running a body no record describes (sr_tail_drain_run) */
    uint32_t drain_body;       /* the innermost such body, in a build with resume points */
    size_t scopes_live;        /* callback or interrupt scopes open on this fiber */
    SrModuleBases module_bases; /* which image of a module loaded twice its bodies run in (#3974) */
    struct SrSuspendedStack *suspended;
    SrInlineCalls inline_calls;
    struct SrAotReturnBoundaryScope *scope;
    uint32_t guest_top;
} SrAotReturnBoundaryStack;

/* A same-fiber callback or interrupt may run while caller frames are suspended.
 * Its floor prevents the nested return path from popping those frames. A callback or interrupt
 * entry opens one whether or not the thread has a call record yet (its own code may be in the
 * dispatcher or the interpreter), so sr_resume_describe counts the open scopes and refuses the
 * thread while there is one (#2172). The nested entries that open none (sr_call_body, the
 * COSIM guest lane) begin a call record it refuses by its shape. */
typedef struct SrAotReturnBoundaryScope {
    size_t depth;
    size_t previous_floor;
    struct SrAotReturnBoundaryScope *previous;
    uint32_t interrupted_sp, interrupted_top;   /* the interrupted code's live stack */
    uint32_t handler_sp;                        /* where the handler's own begins */
} SrAotReturnBoundaryScope;

#ifdef SR_VERIFY
/* Sampled in-play differential checking (src/rt/verify.c, issue #1843). Verify builds only. */
#define SR_VERIFY_STOP_SYSCALL 1
#define SR_VERIFY_STOP_IMPORT  2
extern int sr_verify_suppress_direct;
void sr_verify_begin(CpuState *s, uint32_t target, uint32_t call_pc, uint32_t resume_pc);
void sr_verify_note_entry(uint32_t target);
void sr_verify_end(CpuState *s, const SrAotReturnBoundary *boundary);
void sr_verify_at_stop(CpuState *s, int kind, uint32_t code, uint32_t pc);
void sr_verify_note_preempt(const char *why);
void sr_verify_abandon(const char *why);
/* Write SR_VERIFY_REPORT now, once. The runtime's _Exit paths skip atexit and call this. */
void sr_verify_report_now(void);
#define SR_VERIFY_REPORT_NOW() sr_verify_report_now()
#else
#define SR_VERIFY_REPORT_NOW() ((void)0)
#endif

extern SrAotReturnBoundary *sr_aot_return_boundary_top;
int sr_aot_return_boundary_begin(CpuState *s, uint32_t resume_pc,
                                 uint32_t call_pc, uint32_t has_resume_pc);
int sr_aot_return_boundary_end(CpuState *s);
void sr_note_pc_read(const CpuState *s, uint32_t link);
/* A computed TAIL transfer (dispatch_tail_step) onto the resume PC of the innermost live call
 * that has it, before any dispatch-owned call, with $sp exactly that call's entry $sp: that
 * call's return. Latches the target on the top call, whose end check unwinds to it, and
 * returns 1; otherwise 0, and the transfer is dispatched as usual. */
int sr_aot_return_boundary_capture_tail_return(CpuState *s, uint32_t target);
/* How many guest returns past their caller the runtime has unwound (#1034). */
uint64_t sr_aot_return_unwind_count(void);
void sr_aot_return_boundaries_reset(void);
void sr_aot_return_boundary_stack_swap(SrAotReturnBoundaryStack *other);
void sr_aot_return_boundary_stack_destroy(SrAotReturnBoundaryStack *stack);
/* 1 when a live call of a fiber returns into [start, end). `stack` holds the calls of one that is
 * switched out; NULL names the running fiber. */
int sr_aot_return_boundary_returns_into(const SrAotReturnBoundaryStack *stack, uint32_t start,
                                        uint32_t end);
/* `interrupted_sp` is $sp before the handler's stack was installed, `handler_sp` the handler's first. */
void sr_aot_return_boundary_scope_begin(SrAotReturnBoundaryScope *scope, uint32_t interrupted_sp,
                                        uint32_t handler_sp);
int sr_aot_return_boundary_scope_end(CpuState *s,
                                     const SrAotReturnBoundaryScope *scope,
                                     const char *owner);

/* An interpreted transfer to the resume PC of the innermost live linked call of `s` is that
 * call's return: record it as SR_AOT_RETURN_CAPTURE would and return 1, so the interpreter
 * hands back to the native caller instead of running its continuation a second time. */
int sr_aot_return_boundary_capture_resume(CpuState *s, uint32_t target);

/* 1 when `target` is the resume PC of a live linked call of `s` above the floor whose callee
 * entry $sp is at or below `sp`: an interpreted `jr $ra` there returns past the call the
 * interpreter runs for, to that call's caller (#2016). A restored suspended
 * $sp also hands back for the caller to check its PC (#4937). */
int sr_aot_return_boundary_encloses_resume(CpuState *s, uint32_t target, uint32_t sp);

/* 1 when a stack switch returns to its parent, or a callback or interrupt
 * handler runs and `sp` is in a frame of the code it interrupted.
 * `entry_sp` is the $sp the handler was entered at if it has no linked call yet. That code goes on
 * by itself after the handler, so a return there, a throw's or a longjmp's, is none (#4301). */
int sr_aot_return_boundary_in_interrupted_code(const CpuState *s, uint32_t entry_sp, uint32_t sp, int left_frame);

/* Record an interpreted `jr $ra` target on the innermost live linked call of `s`, as
 * SR_AOT_RETURN_CAPTURE does for a native one, so that call's end check resolves it as it
 * does for native code (#2016). With `resume_pc`, only on a call that resumes there. Returns 0
 * when there is no such call. */
int sr_aot_return_boundary_capture_return(CpuState *s, uint32_t target, const uint32_t *resume_pc);

/* ---- Resume at a PC (#2172; "Resume at a PC" in docs/ARCHITECTURE.md) -------------------
 *
 * A guest thread's host frames cannot be saved, so a direct save state holds the data they
 * were built from: one SrResumeFrame per generated body the thread is inside, outermost
 * first. Resuming rebuilds the return-boundary records, enters each body again at its resume
 * point and so rebuilds the host frames; from there the thread runs the same generated code
 * an uninterrupted run would. Only bodies translated with codegen.py --state-resume have
 * resume points. Everything else is refused by name: sr_resume_describe refuses a thread it
 * cannot describe exactly, and sr_resume_validate refuses a frame list before any guest or
 * runtime state changes. Guest code runs on one host thread at a time, so the request and the
 * descent below are process state, not per-fiber state: nothing yields during a descent.
 *
 * A thread is parked when sr_yield's own switch has switched it out. The running fiber is
 * never parked, even inside sr_yield with its point named: the rest of that yield (interrupt
 * and callback service, the decision to switch) has not run. A capture therefore describes
 * threads from the scheduler's side, sched_resume_describe. */
#define SR_RESUME_POINT_ENTRY 1u /* parked at the body's entry yield: it runs from its first word */
#define SR_RESUME_POINT_YIELD 2u /* parked at a loop edge's yield: it continues at the edge's target */
#define SR_RESUME_POINT_CALL  3u /* inside a direct call: it continues when the frame above returns */
/* Inside an import whose wait is data (sched_state_describe): the frame is the import's stub, whose
 * whole body is the import, and pc is the import's NID. No generated code is entered for it: the
 * runtime finishes the import (sr_resume_import) and the call below continues. */
#define SR_RESUME_POINT_IMPORT 4u

typedef struct SrResumeFrame {
    uint32_t body; /* entry address of the generated body this frame runs in */
    uint32_t pc;   /* the resume point: the parked PC, the return PC of the frame's live call, or
                    * the NID of the import the frame waits in */
    uint32_t kind; /* SR_RESUME_POINT_*; one PC can be two kinds of point with two continuations */
    uint32_t sp;   /* the body's entry $sp: the $sp of the call that entered it */
    /* Not 0: the body was not entered by the call itself but by a tail transfer of the body before it,
     * and the call's drain runs it. Then these hold too, else they are 0. */
    uint32_t tail;       /* SR_RESUME_TAIL, with SR_TAIL_OWES and SR_TAIL_RELEASES of the chain so far */
    uint32_t call_sp;    /* the $sp of the call */
    uint32_t restore_sp; /* what the chain owes: its first restore, and the bound of its release */
    uint32_t release_sp;
    /* With SR_RESUME_TAIL_COMPUTED: 0 in the body the computed jump reached, else the same three of the
     * direct transfers behind it, which that step's own dispatch drains (sr_tail_drain_segment). */
    uint32_t step;
    uint32_t step_restore_sp;
    uint32_t step_release_sp;
} SrResumeFrame;
#define SR_RESUME_TAIL 4u
#define SR_RESUME_TAIL_COMPUTED 8u /* the drain is in one dispatch of a computed target (dispatch_tail_step) */

#define SR_RESUME_MAX_FRAMES 4096u

/* sr_resume_status_name gives each a stable name. */
typedef enum SrResumeStatus {
    SR_RESUME_OK = 0,
    /* sr_resume_describe: the thread is not at a point a frame list describes exactly. */
    SR_RESUME_NO_FRAMES,           /* "no-frames": no live call; the thread is not in guest code */
    SR_RESUME_SCOPE_LIVE,          /* "callback-or-interrupt-live": a nested host-to-guest entry */
    SR_RESUME_TAIL_CHAIN_LIVE,     /* "tail-chain-live": a tail drain's chain state is on the host stack */
    SR_RESUME_FOREIGN_STATE,       /* "foreign-cpu-state": a call record of another CpuState */
    SR_RESUME_ROOT_NOT_HOST_ENTRY, /* "root-not-host-entry": the outermost call is not a host entry's own */
    SR_RESUME_RETURN_IN_FLIGHT,    /* "return-in-flight": a call record holds a captured return or an unwind */
    SR_RESUME_FRAME_NOT_DESCRIBED, /* "frame-not-described": a call no state-resumable call site began */
    SR_RESUME_FRAME_CHAIN,         /* "frame-chain": a frame's body is not the one the call below it entered */
    SR_RESUME_FRAME_SP,            /* "frame-sp": a body's entry $sp is not its call's $sp */
    SR_RESUME_NOT_PARKED,          /* "not-parked": running, switched out inside a call, or at no resume point */
    SR_RESUME_TOO_MANY_FRAMES,     /* "too-many-frames" */
    /* sr_resume_validate: the frame list is not one this build can resume. */
    SR_RESUME_BAD_FRAMES,          /* "bad-frames": no frames, or a kind this build does not know */
    SR_RESUME_BODY_NOT_REGISTERED, /* "body-not-registered" */
    SR_RESUME_BODY_STALE,          /* "body-stale": the guest overwrote the body's code */
    SR_RESUME_BODY_NOT_RESUMABLE,  /* "body-not-resumable": not translated with --state-resume */
    SR_RESUME_NO_RESUME_POINT,     /* "no-resume-point": the body has no such point */
    SR_RESUME_POINT_KIND,          /* "resume-point-kind": a call point innermost, or a park below a frame */
    SR_RESUME_BUSY,                /* "resume-busy": the fiber already holds call records or a transfer */
    SR_RESUME_SUSPENDED_STACK,     /* "suspended-stack": a guest coroutine is waiting to resume */
} SrResumeStatus;

const char *sr_resume_status_name(SrResumeStatus status);

/* The frames of the switched-out thread whose return-boundary stack is `stack` and whose call
 * records name the CpuState `s`, outermost first. Refuses unless the outermost call is a host
 * entry's own dispatch of a body, every other live call was begun by a call site of a
 * state-resumable body, direct or dispatched to a translated body, each body is the one its call entered, no tail drain, callback or
 * captured return is live, and the innermost body named a resume point before the switch.
 * `detail` (may be NULL) names the frame that refused.
 *
 * `stack` is the descriptor the scheduler swapped out. NULL names the running fiber, which is
 * refused: "no-frames" when it has no call record, else "not-parked". This function cannot
 * tell which switch put a thread out; sched_resume_describe adds that (the switch was
 * sr_yield's own, and the thread is in no import). */
SrResumeStatus sr_resume_describe(const SrAotReturnBoundaryStack *stack, const CpuState *s,
                                  SrResumeFrame *frames, uint32_t capacity, uint32_t *count,
                                  char *detail, size_t detail_cap);

/* The same for a thread switched out inside the import `nid`, whose stub the innermost call
 * entered: every frame but the last is a call point, and the last is the stub's import point. The
 * stub is checked: its first guest word is `jr $ra`, so finishing the import finishes its body.
 * Whether the import's wait can be continued from data is the caller's question. */
SrResumeStatus sr_resume_describe_import(const SrAotReturnBoundaryStack *stack, const CpuState *s,
                                         uint32_t nid, SrResumeFrame *frames, uint32_t capacity,
                                         uint32_t *count, char *detail, size_t detail_cap);

/* Finishes the import `nid` a restored thread was waiting in, as its handler and sr_syscall would
 * have after the wait. NULL (the default) refuses every import point. */
extern void (*sr_resume_import)(CpuState *s, uint32_t nid);

/* Whether this build can resume `frames`: every body registered, current and state-resumable,
 * every point one the body has, a call point in every frame but the innermost and a parked or an
 * import point there, and each call point's callee the body of the frame above. Asks each body about
 * its point: the body's first statement takes the question to its switch, so no guest
 * instruction, yield point or host-stack check runs, no guest state changes, and it may be
 * called from any host context. */
SrResumeStatus sr_resume_validate(CpuState *s, const SrResumeFrame *frames, uint32_t count,
                                  char *detail, size_t detail_cap);

/* dispatch_from_host for a restored thread: validate, rebuild the fiber's call records, enter
 * the outermost body at its resume point and return when it returns to the host. A refusal
 * (anything but SR_RESUME_OK) is returned before any state changes; a stop after that ends the
 * run by name, as dispatch_from_host does. */
SrResumeStatus dispatch_resume_from_host(CpuState *s, const SrResumeFrame *frames, uint32_t count,
                                         char *detail, size_t detail_cap);

/* The stop event of a RESUME_FAULT, for a caller that ends the run on such a refusal. */
void dispatch_record_resume_fault(void);

/* The generated side. A state-resumable body tests sr_resume_request at its entry and, when
 * set, takes its frame and jumps to the point's label. */
typedef struct SrResumeEntry {
    uint32_t pc;
    uint32_t kind;
    uint32_t sp;
    uint32_t probe; /* sr_resume_validate is asking: report the point's kind and return */
} SrResumeEntry;
#define SR_RESUME_KEY(kind, pc) (((uint64_t)(kind) << 32) | (uint64_t)(uint32_t)(pc))
extern const SrResumeFrame *sr_resume_request;
extern size_t sr_tail_drains_live;
extern uint32_t sr_tail_drain_body;
/* 1 once a state-resumable body is registered: only such a build keeps what describing a thread needs
 * beyond the ordinary call records, so any other pays one untaken branch. */
extern int sr_resume_build;
void sr_resume_register_body(uint32_t body, RecompFn fn);
size_t sr_resume_body_count(void);   /* 0: the program was not translated with --state-resume */
SrResumeEntry sr_resume_take(CpuState *s, uint32_t body);
void sr_resume_inner(CpuState *s);
void sr_resume_probe_hit(uint32_t kind, uint32_t callee);
void sr_resume_no_point(CpuState *s, uint32_t body, const SrResumeEntry *entry);
/* What a dispatched call's point reports as its callee: any body. The target was a register's. */
#define SR_RESUME_ANY_CALLEE 1u
/* `callee` is the body a call point's call entered, 0 at a parked point. */
#define SR_RESUME_AT(entry, point_kind, callee) do { \
    if (__builtin_expect((entry).probe != 0u, 0)) { \
        sr_resume_probe_hit((point_kind), (callee)); \
        return; \
    } \
} while (0)

/* A direct call site of a state-resumable body: the ordinary boundary, plus the callee and the
 * calling body's identity and entry $sp. */
static inline int sr_aot_return_boundary_begin_at(CpuState *s, uint32_t resume_pc, uint32_t call_pc,
                                                  uint32_t callee, uint32_t caller_body,
                                                  uint32_t caller_sp) {
    if (sr_aot_return_boundary_begin(s, resume_pc, call_pc, 1u)) return 1;
    SrAotReturnBoundary *boundary = sr_aot_return_boundary_top;
    boundary->callee = callee;
    boundary->caller_body = caller_body;
    boundary->caller_sp = caller_sp;
    boundary->flags = SR_BOUNDARY_CALLEE | SR_BOUNDARY_SITE;
    return 0;
}
/* A state-resumable body about to enter sr_yield names where it continues, on the record of
 * the call it runs under; the record follows the fiber. */
static inline void sr_resume_park(CpuState *s, uint32_t body, uint32_t pc, uint32_t kind,
                                  uint32_t sp) {
    SrAotReturnBoundary *boundary = sr_aot_return_boundary_top;
    if (boundary == NULL || boundary->state != s) return;
    boundary->park_body = body;
    boundary->park_pc = pc;
    boundary->park_kind = kind;
    boundary->park_sp = sp;
    boundary->flags |= SR_BOUNDARY_PARKED;
}
static inline void sr_resume_unpark(CpuState *s) {
    SrAotReturnBoundary *boundary = sr_aot_return_boundary_top;
    if (boundary != NULL && boundary->state == s) boundary->flags &= ~SR_BOUNDARY_PARKED;
}

/* The register `word` copies into `*dest`, or 0 when it copies none: an ADDI or ADDIU, which may
 * add an offset, an ORI or XORI with 0, a sum, difference, OR or XOR with $zero, an AND or OR of
 * a register with itself, or a shift by 0. _copy_source in tools/codegen.py is the same list for
 * generated code (tools/test_codegen_entry_semantics.py compares them). */
static inline uint32_t sr_copy_source(uint32_t word, uint32_t *dest) {
    const uint32_t op = word >> 26, fn = word & 0x3Fu;
    const uint32_t rs = (word >> 21) & 31u, rt = (word >> 16) & 31u;
    *dest = op ? rt : (word >> 11) & 31u;
    if (op == 0x08u || op == 0x09u || ((op == 0x0Du || op == 0x0Eu) && (word & 0xFFFFu) == 0u)) return rs;
    if (op != 0u) return 0u;
    if ((fn == 0x20u || fn == 0x21u || fn == 0x25u || fn == 0x26u) && (rs == 0u || rt == 0u)) return rs | rt;
    if (((fn == 0x22u || fn == 0x23u) && rt == 0u) || ((fn == 0x24u || fn == 0x25u) && rs == rt)) return rs;
    return (fn == 0x00u || fn == 0x02u || fn == 0x03u) && (word & 0x03E007C0u) == 0u ? rt : 0u;
}

/* Whether `word` gives $sp a new value: every instruction whose destination is $sp, except the adjustments
 * of a frame by name: `addiu`, `addi`, `addu`, `add` and `and` with $sp, `subu` and `sub` from $sp, a shift
 * of $sp by a constant, and an `ins` that clears up to 16 of its lowest bits. The destination is the field
 * that the instruction writes. A load's address register is no part of it, so `lw sp, 16(sp)` counts, and so
 * does a write that keeps some bits of $sp (`lwl`, or an `ins` of another register). Where $sp landed then
 * decides what the write means (sr_note_stack_set). _replaces_sp in tools/codegen.py is the same rule for
 * generated code, and tools/test_codegen_entry_semantics.py holds both to answers worked out by hand. */
static inline int sr_replaces_sp(uint32_t word) {
    const uint32_t op = word >> 26, fn = word & 0x3Fu;
    const uint32_t rs = (word >> 21) & 31u, rt = (word >> 16) & 31u, rd = (word >> 11) & 31u;
    if (op == 0x1Fu && fn == 0x20u) return rd == 29u;   /* wsbh, wsbw, seb, seh, bitrev */
    if (op != 0u) {
        if (rt != 29u) return 0;
        if (op == 0x08u || op == 0x09u) return rs != 29u;
        if (op == 0x1Fu) return fn == 0x00u || (fn == 0x04u && (rs != 0u || (word & 0x87C0u) != 0u));   /* ext, ins */
        return (op >= 0x0Au && op <= 0x0Fu) || (op >= 0x20u && op <= 0x26u) || op == 0x30u || op == 0x38u ||
               (op == 0x10u && rs == 0u) || (op == 0x11u && (rs == 0u || rs == 2u)) ||   /* mfc0, mfc1, cfc1 */
               (op == 0x12u && rs == 3u);                                               /* mfv, mfvc */
    }
    /* The functions that write rd: shifts, jalr, movz, movn, mfhi, mflo, clz, clo, add to nor, slt to min. */
    if (rd != 29u || (UINT64_C(0x00003CFF00C50EDF) >> fn & 1u) == 0u) return 0;
    if (fn == 0x00u || fn == 0x02u || fn == 0x03u) return rt != 29u || rs != 0u;
    if (fn == 0x20u || fn == 0x21u || fn == 0x24u) return rs != 29u && rt != 29u;
    return (fn != 0x22u && fn != 0x23u) || rs != 29u;
}

/* A stack switch split by a tail transfer (#6201). A move of $sp out of the call's frame starts one,
 * and left_sp is the frame's bottom until a move comes back into it. Each switch has its own bottom:
 * the frame may have grown since the last one. A switch that starts and ends in the same body needs
 * no help. */
static inline void sr_stack_reentry(SrAotReturnBoundary *call, uint32_t after) {
    if (after < call->left_sp || after > call->call_sp) return;
    if (call->flags & (SR_BOUNDARY_SP_HANDED | SR_BOUNDARY_SP_OWED))
        call->flags |= SR_BOUNDARY_SP_SPLIT;
    call->flags &= ~(SR_BOUNDARY_SP_OUT | SR_BOUNDARY_SP_HANDED | SR_BOUNDARY_SP_OWED);
}

/* Arithmetic can bring a later piece back too. Check the resulting $sp at
 * the next set, handoff or return, without marking ordinary frame adjustments. */
static inline void sr_stack_adjusted(SrAotReturnBoundary *call, uint32_t sp) {
    if (call->flags & (SR_BOUNDARY_SP_HANDED | SR_BOUNDARY_SP_OWED))
        sr_stack_reentry(call, sp);
}

static inline void sr_note_stack_set(const CpuState *s, uint32_t before) {
    SrAotReturnBoundary *call = sr_aot_return_boundary_top;
    if (!call || call->state != s || !call->has_resume_pc) return;
    sr_stack_adjusted(call, before);
    const uint32_t after = s->r[29];
    if (call->flags & SR_BOUNDARY_SP_OUT) {
        if (call->flags & SR_BOUNDARY_SP_OWED) {
            call->flags &= ~SR_BOUNDARY_SP_OWED;
            call->flags |= SR_BOUNDARY_SP_HANDED;
        }
        sr_stack_reentry(call, after);
    } else if (before <= call->call_sp && (after < before || after > call->call_sp)) {
        call->left_sp = before;
        call->flags |= SR_BOUNDARY_SP_OUT;
    }
}

static inline void sr_note_stack_handoff(CpuState *s, int owes) {
    SrAotReturnBoundary *call = sr_aot_return_boundary_top;
    if (!call || call->state != s || !(call->flags & SR_BOUNDARY_SP_OUT)) return;
    sr_stack_adjusted(call, s->r[29]);
    if (!(call->flags & SR_BOUNDARY_SP_OUT)) return;
    /* A move into $sp can be an alloca. If the piece still owes its frame,
     * wait for another stack write before treating it as a switch. */
    if (!(call->flags & SR_BOUNDARY_SP_HANDED))
        call->flags |= owes ? SR_BOUNDARY_SP_OWED : SR_BOUNDARY_SP_HANDED;
}

/* The end of such a call: keep the $sp the guest returned with, before the last piece or the drain
 * puts back one that was right for a piece alone. */
static inline void sr_note_stack_return(const CpuState *s) {
    SrAotReturnBoundary *call = sr_aot_return_boundary_top;
    if (!call || call->state != s || !call->observed_target) return;
    /* A handed stack already keeps the guest return. Only an owed
     * restore still needs proof that arithmetic brought the frame back. */
    if (call->flags & SR_BOUNDARY_SP_OWED) sr_stack_reentry(call, s->r[29]);
    if (!(call->flags & (SR_BOUNDARY_SP_HANDED | SR_BOUNDARY_SP_SPLIT)) ||
        (call->flags & SR_BOUNDARY_SP_RETURNED)) return;
    call->left_sp = s->r[29];
    call->flags |= SR_BOUNDARY_SP_RETURNED;
}

/* Generated `jr $ra` captures before its delay slot. Keep the hot transfer path
 * inline: one target store per return, with the linked-call comparison at the
 * boundary after the native body returns. A return address of 0 is a null code pointer
 * (#1375): the host never hands one out (SR_HOST_RETURN_PC). */
#define SR_AOT_RETURN_CAPTURE(s, target) do { \
    if (__builtin_expect((uint32_t)(target) == 0u, 0)) sr_null_return_address((s)); \
    SrAotReturnBoundary *sr_aot_boundary_ = sr_aot_return_boundary_top; \
    if (sr_aot_boundary_ != NULL && sr_aot_boundary_->state == (s)) \
        sr_aot_boundary_->observed_target = UINT64_C(0x100000000) | (uint32_t)(target); \
} while (0)

/* TAIL transfer protocol (#855).
 *
 * A guest TAIL transfer -- `j`, `jr rs`, `jalr $zero` or a branch to another body, or a
 * fall-through into another entry -- must not nest a native call: a guest loop of tail
 * transfers would otherwise grow the host stack without bound while guest call depth stays
 * constant. Generated code records the transfer here and returns; whoever invoked that body
 * drains it: a generated CALL site (SR_TAIL_DRAIN), dispatch_call_aot, or sr_call_body. Each
 * drained body may record the next transfer, so a whole chain runs in one native frame.
 *
 * Guest code runs on one OS thread, and a recorded transfer is consumed before any guest
 * instruction runs, so one slot suffices and it is never live across a yield (asserted at
 * the yield, syscall and dispatch entry points). A callable body owes its caller the
 * restore of its entry SP once the chain completes; the drain applies the first restore
 * recorded in its chain, which is the value the nested native returns used to leave. It
 * gives back a frame the chain handed on live, so it only raises SP: a chain that ends
 * above it left through a longjmp or an unwind, or freed a frame that a body owing no
 * restore (one that switched stacks) allocated and handed on, and the guest's SP stands
 * (#1935).
 *
 * A body whose $sp load left its frame, a context switch or a longjmp, may have moved the
 * guest out of frames the chain entered before it, so its record releases them
 * (SR_TAIL_RELEASES) with a bound, `release_sp`: a load below where $sp was (a switch) leaves
 * every frame, and one at or above the body's entry $sp leaves those whose restore is at or
 * below the $sp it loaded. A write of $sp from two other registers gets the same verdict as a
 * load. One that moves $sp by a register (`addu sp, sp, reg`) leaves only at or above the
 * entry SP, as eh_return's `addu sp, sp, v1` does (#3576), with the $sp it landed on as the
 * bound; moving down, an alloca by a negative size, it stays. An alloca's
 * `subu sp, sp, reg` is an ordinary frame adjustment and keeps the restore. A load that
 * stays inside an earlier body's frame, such as an alloca free in a piece of it, keeps that
 * body's restore. At the load, a switch to a stack
 * that itself lies inside that frame (a coroutine stack in a caller's locals) looks the same,
 * so it also keeps the restore, and the chain ends at that body's entry SP instead of on the
 * switched stack; that case stays open (#1935). A voided restore is no longer the
 * first, and a later body's restore is again. A body that ends that way by returning, with no
 * record, says so in `released` (sr_tail_note_exit) for the drain that ran it; every other
 * invoker clears it, since the body's caller is then native code that goes on in its own
 * frame (#1935).
 *
 * A transfer to a computed target is one dispatch (dispatch_tail_step), except a jump onto the
 * resume PC of a live linked call at exactly that call's entry $sp: that is the call's return,
 * and it ends the drain (sr_aot_return_boundary_capture_tail_return). The direct transfers
 * that follow it used to nest inside that dispatch, so the step drains them itself
 * (sr_tail_drain_segment): exception and ERET flow they raise is handled by the step's own
 * dispatch, at the SP the nested model had there. The step hands only the next computed
 * transfer back to the enclosing drain, so native depth stays constant. */
typedef struct {
    RecompFn fn;            /* native body of a known target, or NULL to dispatch by address */
    CpuState *state;        /* the CpuState that recorded the transfer */
    uint32_t target;        /* guest target address */
    uint32_t restore_sp;    /* the recording body's entry SP, when it owes the restore */
    uint32_t release_sp;    /* the release's bound: earlier restores at or below it are void */
    uint8_t pending;
    uint8_t has_restore;    /* SR_TAIL_OWES and SR_TAIL_RELEASES */
    uint8_t released;       /* the body just run returned out of its frame (no record) */
} SrTailTransfer;
/* The recording body owes `restore_sp` once the chain completes. */
#define SR_TAIL_OWES 1u
/* The recording body loaded $sp out of its frame: the restores recorded before it at or below
 * `release_sp` are void. A drain segment passes on both bits for its part of the chain, the
 * release first. */
#define SR_TAIL_RELEASES 2u
/* The bound of a load below where $sp was: it leaves every frame. */
#define SR_TAIL_RELEASES_ALL 0xFFFFFFFFu
extern SrTailTransfer sr_tail_transfer;    /* defined in guest_interp.c */
/* Fatal, named stop for a broken protocol (double record, leaked slot, foreign state). */
void sr_tail_fatal(const char *what, uint32_t target);
/* Run every pending transfer to completion, then apply the chain's SP restore. */
void sr_tail_drain(CpuState *s);
/* The same for a restored thread, from the middle of one body (sr_resume_inner): `enter` goes on in it,
 * and `chain`, `restore_sp` and `release_sp` are what the chain owed when it was entered. */
void sr_tail_drain_resumed(CpuState *s, uint32_t chain, uint32_t restore_sp, uint32_t release_sp,
                           void (*enter)(CpuState *s));
/* The same for the direct transfers behind a computed one, inside that step's dispatch. */
void sr_tail_segment_resumed(CpuState *s, uint32_t chain, uint32_t restore_sp, uint32_t release_sp,
                             void (*enter)(CpuState *s));
/* Inside a computed step's dispatch: run the pending direct transfers, stopping at exception
 * flow or at the next computed transfer, which is left for the enclosing drain. */
void sr_tail_drain_segment(CpuState *s);
/* One dispatch of a recorded computed target (recomp.c). It drains only that target's direct
 * successors; the enclosing drain loop runs the next computed transfer. */
void dispatch_tail_step(CpuState *s, uint32_t target);

/* `verdict` is SR_TAIL_OWES, SR_TAIL_RELEASES or 0, and `sp` the SP it names: the entry SP
 * owed, or the release's bound. */
static inline void sr_tail_record(CpuState *s, uint32_t target, RecompFn fn,
                                  uint32_t sp, uint32_t verdict) {
    if (sr_tail_transfer.pending) sr_tail_fatal("tail-transfer-recorded-twice", target);
    sr_tail_transfer.fn = fn;
    sr_tail_transfer.state = s;
    sr_tail_transfer.target = target;
    sr_tail_transfer.restore_sp = (verdict & SR_TAIL_OWES) ? sp : 0u;
    sr_tail_transfer.release_sp = (verdict & SR_TAIL_RELEASES) ? sp : 0u;
    sr_tail_transfer.has_restore =
        (uint8_t)(verdict & (SR_TAIL_OWES | SR_TAIL_RELEASES));
    sr_tail_transfer.pending = 1u;
}
/* The bound of the release a generated body's checked $sp load from `before` to `after` makes
 * (_sp_load_check in tools/codegen.py), given the SP the body named so far, its entry SP or
 * an earlier release's bound: a load below where $sp was, and below the entry SP, leaves every
 * frame, and one at or above the entry SP the frames whose restore is at or below `after`
 * (#1935). */
static inline uint32_t sr_tail_release_bound(uint32_t named, uint32_t before, uint32_t after) {
    if (after < before && after < named) return SR_TAIL_RELEASES_ALL;
    return after > named ? after : named;
}
/* The word that a sum or difference of the registers `a` and `b` set $sp from: the one nearer to
 * `sp`, the result, since the other is the distance. */
static inline uint32_t sr_sp_sum_from(uint32_t sp, uint32_t a, uint32_t b) {
    const uint32_t to_a = sp - a < a - sp ? sp - a : a - sp;
    const uint32_t to_b = sp - b < b - sp ? sp - b : b - sp;
    return to_a <= to_b ? a : b;
}
/* Where a body stands after it set $sp away from its frame (#5961, #5992): the one rule of
 * generated code (_sp_set_check in tools/codegen.py) and of the interpreter (note_sp_load).
 *
 * `*left` is where $sp was when the body left its frame, and 0 in it: the function then does
 * nothing and returns 0. `entry` is its entry $sp. The write moved $sp from `before` to `after`,
 * and `from` is the word it set $sp from, a loaded one or another register's, to which an
 * `addiu $sp, reg, imm` or a sum (sr_sp_sum_from) adds a distance. `loaded` is 0 for a move of a
 * register that holds no loaded word, an ordinary frame adjustment.
 *
 * When that move starts in, lands in or crosses the frame the body kept, from `*left` up to
 * `entry`, the body is back in it and owes its restore as if it had never left. The frame was
 * live all along, so no other stack, above it or below, holds those addresses. Anywhere else the
 * body is still away, and where it stands decides which earlier restores are void: at or above
 * `entry` those at or below $sp, and on a stack below the frame every one. A body that went up
 * may have stayed on its own stack, as an alloca free in a piece does, and pushed a frame there
 * since: the frame it keeps then reaches down to `before`. */
static inline int sr_sp_set_away(uint32_t entry, uint32_t before, uint32_t from, uint32_t after,
                                 int loaded, uint32_t *left, uint32_t *verdict, uint32_t *named) {
    if (*left == 0u) return 0;
    if (before < *left && *named != SR_TAIL_RELEASES_ALL) *left = before;
    if ((from < after ? from : after) <= entry && (from < after ? after : from) >= *left) {
        *left = 0u;
        *verdict = SR_TAIL_OWES;
        *named = entry;
    } else if (loaded || (*verdict == SR_TAIL_RELEASES && after >= entry)) {
        *verdict = SR_TAIL_RELEASES;
        *named = after >= entry ? after : SR_TAIL_RELEASES_ALL;
    }
    return 1;
}
/* Whether a body that left its frame and releases the restores up to `named` may be on another
 * stack, so that a copy of $sp it takes counts as a loaded word (#5961): on a stack below, where
 * every restore is void, or at or above its entry $sp. One that went up and has pushed its way
 * back below `entry` never left its own stack, since no stack above reaches down there. */
static inline int sr_sp_may_be_away(uint32_t entry, uint32_t sp, uint32_t named) {
    return named == SR_TAIL_RELEASES_ALL || sp >= entry;
}
/* A guest exit that returns with no record: `verdict` and `sp` are the body's _sp_kept and
 * _sp_named (#1935). */
static inline void sr_tail_note_exit(uint32_t verdict, uint32_t sp) {
    if (verdict & SR_TAIL_RELEASES) {
        sr_tail_transfer.released = 1u;
        sr_tail_transfer.release_sp = sp;
    }
}
/* A direct CALL completes the callee's chain; a release at its end is the callee's own. */
#define SR_TAIL_DRAIN(s) do { \
    if (__builtin_expect(sr_tail_transfer.pending != 0u, 0)) sr_tail_drain(s); \
    sr_tail_transfer.released = 0u; \
} while (0)
/* Invoke a native body and complete its tail chain (runtime direct calls). */
static inline void sr_call_body(RecompFn fn, CpuState *s) {
    if (sr_aot_return_boundary_begin(s, 0u, s->pc, 0u)) return;
    fn(s);
    if (sr_tail_transfer.pending) sr_tail_drain(s);
    sr_tail_transfer.released = 0u;
    if (sr_aot_return_boundary_end(s)) return;
}
/* A recorded transfer must never survive to a yield, syscall or new dispatch. */
static inline void sr_tail_assert_empty(const char *where) {
    if (sr_tail_transfer.pending) sr_tail_fatal(where, sr_tail_transfer.target);
}

/* Tracing. When a trace file is open, the generated code reports each instruction. sr_begin
 * snapshots the register file and records pc/op; sr_end diffs and emits the line, with an
 * optional store (addr/size) read back from guest memory. Emit order follows PPSSPP: a branch
 * reports before its delay slot. */
int  sr_trace_open(const char *path, const char *target, uint32_t start_pc);
void sr_trace_close(void);
/* The SR_TRACE_PC address window over this trace is declared in flight_recorder.h and
 * implemented in src/rt/flight_recorder.c, with the runtime's other opt-in diagnostics. */
/* Throughput: the generated chunks emit an sr_begin/sr_end pair around *every* guest
 * instruction (~1.5M call sites total). Since those huge files must compile at -O0, the
 * release build removes the hooks in the preprocessor. TRACE=1 retains a predicted-false
 * runtime gate and byte-accurate instruction tracing for oracle/diff builds. The address
 * expression passed to sr_end is a pure register-plus-constant computation. */
#ifndef PERF_AOT_INSTRUCTIONS
#define PERF_AOT_INSTRUCTIONS 0
#endif
extern int sr_trace_active;
void sr_begin_impl(CpuState *s, uint32_t pc, uint32_t op);
void sr_end_impl(CpuState *s, uint32_t mem_addr, int mem_size);
#if PERF_AOT_INSTRUCTIONS
#define sr_begin(s, pc, op) do { \
    if (sr_exec_tier == SR_EXEC_TIER_AOT) sr_exec_aot_instructions++; \
    if (__builtin_expect(sr_perf_aot_active, 0)) sr_perf_aot_instruction((pc), (op)); \
    if (__builtin_expect(sr_trace_active, 0)) sr_begin_impl((s), (pc), (op)); \
} while (0)
#define sr_end(s, mem_addr, size) do { \
    if (__builtin_expect(sr_trace_active, 0)) sr_end_impl((s), (mem_addr), (size)); \
} while (0)
#elif defined(SR_INSTRUCTION_TRACE)
#define sr_begin(s, pc, op)       do { if (__builtin_expect(sr_trace_active, 0)) sr_begin_impl((s), (pc), (op)); } while (0)
#define sr_end(s, mem_addr, size) do { if (__builtin_expect(sr_trace_active, 0)) sr_end_impl((s), (mem_addr), (size)); } while (0)
#else
/* The generated chunks are intentionally compiled at -O0 to avoid compiler
 * OOM.  At that optimization level even a predicted-false trace test remains
 * in every guest instruction.  Compile the hooks completely out of release
 * chunks; TRACE=1 restores the byte-accurate oracle/diff instrumentation. */
#define sr_begin(s, pc, op)       ((void)0)
#define sr_end(s, mem_addr, size) ((void)0)
#endif

/* Local guest-register promotion (tools/codegen.py --promote-registers, #284): a
 * promoted instruction writes a C local, and the body writes dirty locals back to
 * s->r[] at every label, control transfer and other boundary. A build that compiles
 * the trace hooks in also mirrors each promoted write at once, so the
 * per-instruction trace and the cosimulation see the architectural register file
 * after every instruction. Elsewhere the mirror compiles out. */
#if PERF_AOT_INSTRUCTIONS || defined(SR_INSTRUCTION_TRACE)
#define SR_PROMO_SYNC(s, i, v) ((s)->r[(i)] = (v))
#else
#define SR_PROMO_SYNC(s, i, v) ((void)0)
#endif

/* HLE boundary marker used by the bring-up driver: a call to an unresolved import stop the
 * traced run so the comparison ends exactly where the reference trace reaches its first syscall. */
void sr_hle_call(CpuState *s, uint32_t nid);
void sr_hle_advance_time(uint32_t us);                                              /* virtual-time charge per HLE (sched.c) */
extern int sr_hit_hle;

/* HLE syscall dispatch. The recompiled import stub at <stub> calls sr_syscall with the NID
 * resolved from the PRX import table. It dispatches to the registered handler (which reads
 * arguments from $a0-$a3 and returns the $v0 value), then poisons the caller-saved temp
 * registers to 0xDEADBEEF exactly as PPSSPP's kernel does, and writes the return to $v0. A
 * NID with no handler logs and stops at the HLE boundary (longjmp) so bring-up can see which
 * import to implement next. sr_last_nid records the most recent dispatched NID. */
uint32_t sr_alloc_uid(void);

/* sceGe display-list GPU (src/rt/ge.c): execute a GE command list, rasterising into VRAM. */
uint32_t ge_run_list(uint32_t addr, int resume);
/* ge_run_list that also stops at a command boundary once *stop is set, after at least one
 * command, or once the run has executed 2^20 commands, exactly as it stops at a stall address:
 * it returns the next command's address, with *stopped set, and resuming there continues the
 * list. (A plain ge_run_list stops by name at that limit, through ge_take_signal_fault.) */
uint32_t ge_run_list_until(uint32_t addr, int resume, atomic_int_least32_t *stop, int *stopped);
/* The 16-bit argument of the FINISH command the last ge_run_list call executed. */
uint32_t ge_last_finish_id(void);
/* Opt-in GE time model (ge.c, SR_GE_TIMING; issue #1296), in GE clocks (the bus clock),
 * measured on a PSP-3000 with CASE=ge-timing: enable charging, the fixed cost of one list
 * (enqueue to finish of an empty list), and the work the last ge_run_list call executed. */
void     ge_timing_set_enabled(int on);
double   ge_timing_list_clk(void);
double   ge_timing_run_clk(void);
/* SR_GE_TRANSITION_TRACE late-write check (issue #69): re-hash the vertex and index bytes of
 * every weighted draw recorded since the last check; a no-op unless the trace is armed. */
void ge_transition_trace_check(const char *why, uint32_t vcount);
extern uint32_t g_ge_stall_addr;
/* SIGNAL list control (ge.c): how many SIGNAL CALLs the running list may nest (the numStacks
 * its sceGeListEnQueue took), the signal function of the running list's callback (0 when it
 * has none: a callback id of -1, or one registered with a NULL signal function), and the
 * fault the last run met, if any: a SIGNAL JUMP, CALL or RET, a RET with the call stack
 * empty, or a SIGNAL behaviour that is not modelled. A fault stops the list
 * at that command; ge_take_signal_fault names it once. */
extern uint32_t g_ge_signal_stack_limit;
uint32_t ge_signal_stack_depth(void);
extern uint32_t g_ge_signal_handler;
typedef struct {
    uint32_t pending;   /* PAUSE or SYNC word waiting for FINISH */
    uint32_t after_end;
    int finish_seen, standing;
} GeSignalState;
extern GeSignalState g_ge_signal_state;
int ge_take_signal_fault(char *detail, size_t size);
/* The caller dispatches the SIGNAL after the run returns. For PAUSE, after_end
 * follows the FINISH pair and the list pauses even without a handler. */
enum { GE_SIGNAL_DISPATCH_MAX = 1, GE_SIGNAL_BEFORE_FINISH = 2 };
typedef struct {
    uint32_t id, behaviour, after_end;
} GeSignalDispatch;
/* Move the dispatches the last run queued into out[] (at most `max`) and return how many;
 * *suspended is nonzero for an interrupt stop, GE_SIGNAL_BEFORE_FINISH at FINISH. */
unsigned ge_take_signal_dispatches(GeSignalDispatch *out, unsigned max, int *suspended);
/* Diagnostic counters the watchdog and statistics reports print (hle.c). The GE ones
 * are kept by ge.c, the MPEG ones by mpeg.c. */
extern uint32_t g_frame_prims;
extern unsigned long g_ge_list_sig, g_ge_prim_count;
extern unsigned long g_list_writes, g_list_nonblack, g_list_clearpx;
extern unsigned long g_ge_list_through_cmds, g_ge_list_transform_cmds;
extern unsigned long g_ge_mip_draws;          /* draws with mip sampling enabled, every route, whole run (#1373) */
extern unsigned long g_ge_mip_lines_printed;  /* "GE mip:" lines printed: 0 or 1 (#1373) */
extern unsigned long g_ge_list_through_vertices, g_ge_list_transform_vertices;
extern unsigned long g_ge_list_through_sprites, g_ge_list_transform_sprites;
extern unsigned long g_ge_pixels;
extern unsigned long g_tex_samples, g_tex_nonzero;
extern unsigned long g_mpeg_put, g_mpeg_getavc, g_mpeg_avcdec, g_mpeg_nodata;
uint32_t ge_framebuffer(void);
/* The 24 data bits last written for GE command `cmd` (0..0xFF); sceGeGetCmd adds the command byte.
 * Callers validate the index first (sceGeGetCmd returns 0x80000102); an out-of-range index yields
 * 0, which is indistinguishable from stored data of 0. */
uint32_t ge_get_cmd(uint32_t cmd);
/* The matrix sceGeGetMtx names by `type` (PSPSDK pspge.h PspMatrixType: bones 0 to 7, then these)
 * as 24-bit float words. Returns the number of words, 12 or 16, or 0 for a type that names none. */
enum { GE_MTX_WORLD = 8, GE_MTX_VIEW = 9, GE_MTX_PROJECTION = 10, GE_MTX_TEXGEN = 11 };
uint32_t ge_get_matrix(uint32_t type, uint32_t words[16]);

/* One run per process. The driver can exit and installs process exit handlers. */
typedef struct SrRuntimeArgs {
    int argc;
    char **argv;
    size_t stack_required;  /* deepest native guest chain in bytes, before unwind space */
} SrRuntimeArgs;
int sr_runtime_run(const SrRuntimeArgs *args);

#define SR_DISPATCH_STACK_SAFETY_MARGIN ((size_t)128u << 10)

/* Host presenter front-end (src/rt/gui.c). gui_init selects the interactive window or the explicit
 * offscreen sink; gui_present accepts a frame from sceDisplaySetFrameBuf and samples live input.
 * NK_APP_NAME, this build's display name (#3395), comes from nk_platform.h's identity block alone. */
#define NK_PLATFORM_IDENTITY_ONLY 1
#include "../core/nk_platform.h"
#undef NK_PLATFORM_IDENTITY_ONLY
#define SR_APP_TITLE NK_APP_NAME  /* the window caption of a run with no game title */
/* Window caption for the running game: "<SR_APP_TITLE> - <game title>". The launcher hands the
 * title of the user's own disc (PARAM.SFO TITLE) to the runtime in SR_GAME_TITLE; these turn it
 * into a safe caption. No game names live here: with no title, or one that sanitises to nothing,
 * the caption is the plain SR_APP_TITLE. Read SR_GAME_TITLE with sr_window_title_from_env: on Windows
 * the narrow getenv gives the PC's code page, whose bytes sr_window_title_sanitize drops (#5636). */
#define SR_WINDOW_TITLE_APP SR_APP_TITLE
#define SR_WINDOW_TITLE_GAME_MAX 96   /* bytes of game title kept, on a character boundary */
#define SR_WINDOW_TITLE_CAP (sizeof(SR_WINDOW_TITLE_APP) + 3 + SR_WINDOW_TITLE_GAME_MAX + 1)

/* Length of the well-formed UTF-8 sequence at s (1..4), or 0 when it is malformed, overlong,
 * a surrogate or beyond U+10FFFF. */
static inline size_t sr_window_title_utf8_len(const unsigned char *s) {
    if (s[0] < 0x80) return 1;
    if (s[0] >= 0xC2 && s[0] <= 0xDF) return (s[1] & 0xC0) == 0x80 ? 2 : 0;
    if (s[0] >= 0xE0 && s[0] <= 0xEF) {
        if ((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80) return 0;
        if (s[0] == 0xE0 && s[1] < 0xA0) return 0;   /* overlong */
        if (s[0] == 0xED && s[1] >= 0xA0) return 0;  /* surrogate */
        return 3;
    }
    if (s[0] >= 0xF0 && s[0] <= 0xF4) {
        if ((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) return 0;
        if (s[0] == 0xF0 && s[1] < 0x90) return 0;   /* overlong */
        if (s[0] == 0xF4 && s[1] >= 0x90) return 0;  /* beyond U+10FFFF */
        return 4;
    }
    return 0;
}

/* One environment value as UTF-8, on Windows from the wide environment (src/rt/hle.c). 1 with *value_out
 * the caller's to free, or NULL when the name is unset; 0 with NULL when it cannot be read. */
int sr_utf8_env_alloc(const wchar_t *name, char **value_out, int *present_out);

/* Copy the printable, valid-UTF-8 part of `raw` into out (capacity cap, always terminated): control
 * characters (C0, DEL, C1) and malformed bytes are dropped, whitespace runs collapse to one space,
 * leading/trailing space is trimmed, and the result stops at SR_WINDOW_TITLE_GAME_MAX bytes on a
 * character boundary. Returns the byte length. */
static inline size_t sr_window_title_sanitize(const char *raw, char *out, size_t cap) {
    size_t n = 0, limit = cap ? cap - 1 : 0;
    int pending_space = 0;
    if (limit > SR_WINDOW_TITLE_GAME_MAX) limit = SR_WINDOW_TITLE_GAME_MAX;
    if (!out || !cap) return 0;
    for (const unsigned char *p = (const unsigned char *)(raw ? raw : ""); *p;) {
        size_t len = sr_window_title_utf8_len(p);
        if (len == 0) { p++; continue; }
        if (len == 1 && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
            pending_space = 1; p++; continue;
        }
        if ((len == 1 && (*p < 0x20 || *p == 0x7F)) || (len == 2 && p[0] == 0xC2 && p[1] < 0xA0)) {
            p += len; continue;
        }
        size_t need = len + ((pending_space && n) ? 1 : 0);
        if (n + need > limit) break;
        if (pending_space && n) out[n++] = ' ';
        pending_space = 0;
        for (size_t i = 0; i < len; i++) out[n++] = (char)p[i];
        p += len;
    }
    out[n] = '\0';
    return n;
}

/* The launcher's SR_GAME_TITLE as sr_window_title_sanitize leaves it: empty when unset or unreadable.
 * Returns the byte length. */
static inline size_t sr_window_title_from_env(char *out, size_t cap) {
    char *raw = NULL;
    int present = 0;
    (void)sr_utf8_env_alloc(L"SR_GAME_TITLE", &raw, &present);
    size_t n = sr_window_title_sanitize(raw, out, cap);
    free(raw);
    return n;
}

/* Format the caption for `game_title` (may be NULL or empty) into out. Returns the byte length. */
static inline size_t sr_window_title_format(const char *game_title, char *out, size_t cap) {
    char title[SR_WINDOW_TITLE_GAME_MAX + 1];
    int n;
    if (!out || !cap) return 0;
    if (sr_window_title_sanitize(game_title, title, sizeof(title)) == 0)
        n = snprintf(out, cap, "%s", SR_WINDOW_TITLE_APP);
    else
        n = snprintf(out, cap, "%s - %s", SR_WINDOW_TITLE_APP, title);
    return n < 0 ? 0 : ((size_t)n < cap ? (size_t)n : cap - 1);
}
/* Shared one-shot gate used by the visible GDI and SDL/Vulkan presenters.
 * The boot-event file is the launcher's handoff marker; headless presenters
 * and already-serviced launches never invoke the supplied window operation. */
typedef void (*SrGuiForegroundRequestFn)(void *context);
static inline bool sr_gui_request_launcher_foreground_once(
    const char *boot_event_file,
    bool window_visible,
    bool headless_presenter,
    bool *request_issued,
    void *context,
    SrGuiForegroundRequestFn raise_window
) {
    if (!boot_event_file || !boot_event_file[0] || !window_visible ||
        headless_presenter || !request_issued || *request_issued || !raise_window) {
        return false;
    }
    *request_issued = true;
    raise_window(context);
    return true;
}
/* The game window opens on the display that holds the launcher window. SDL display IDs are
 * per process, so the launcher (nk_launch.c) passes that display's desktop bounds instead, as
 * SR_LAUNCHER_DISPLAY_BOUNDS=x,y,w,h, and the runtime picks its own display containing the
 * centre of that rectangle. An empty value means the launcher did not know; the runtime then
 * uses the primary display. */
static inline bool sr_display_bounds_field(const char **p, int *out, char end) {
    const char *s = *p;
    bool negative = *s == '-';
    int value = 0, digits = 0;
    if (negative) s++;
    /* At most nine digits, so the value always fits an int; no desktop is that large. */
    while (*s >= '0' && *s <= '9' && digits < 9) {
        value = value * 10 + (*s - '0');
        s++;
        digits++;
    }
    if (digits == 0 || *s != end) return false;
    *out = negative ? -value : value;
    *p = end ? s + 1 : s;
    return true;
}

/* Parse an SR_LAUNCHER_DISPLAY_BOUNDS value into bounds (x, y, w, h). Returns false, leaving
 * bounds unspecified, for NULL, empty, or anything other than four decimal integers separated
 * by commas with a positive width and height. */
static inline bool sr_parse_display_bounds(const char *value, int bounds[4]) {
    const char *p = value;
    if (!p || !bounds) return false;
    if (!sr_display_bounds_field(&p, &bounds[0], ',') ||
        !sr_display_bounds_field(&p, &bounds[1], ',') ||
        !sr_display_bounds_field(&p, &bounds[2], ',') ||
        !sr_display_bounds_field(&p, &bounds[3], '\0'))
        return false;
    return bounds[2] > 0 && bounds[3] > 0;
}

/* The index of the first of `count` displays (x, y, w, h each, in `displays`) whose bounds
 * contain the centre of `bounds`, or -1 when none does; the caller then uses the primary
 * display. A display with no width or height never matches. */
static inline int sr_pick_display(const int bounds[4], const int *displays, int count) {
    if (!bounds || !displays || count <= 0) return -1;
    long long cx = (long long)bounds[0] + bounds[2] / 2;
    long long cy = (long long)bounds[1] + bounds[3] / 2;
    for (int i = 0; i < count; i++) {
        const int *d = displays + 4 * i;
        if (d[2] <= 0 || d[3] <= 0) continue;
        if (cx >= d[0] && cx < (long long)d[0] + d[2] &&
            cy >= d[1] && cy < (long long)d[1] + d[3])
            return i;
    }
    return -1;
}
void     gui_init(const char *title);
/* gui.c, the SDL3/Vulkan runtime only (SR_SDL3VK): opens the player's local guest-memory channel
 * when SR_GUEST_MEMORY_CHANNEL names one, hands its arena to sr_mem_adopt_arena and its vblank
 * wait to sched_set_vblank_host. Call before the first sr_mem_init. 1 when there is no channel
 * to open or it is open; 0 when the named channel cannot be used. It opens no network connection. */
int      gui_guest_memory_channel_install(void);
int      gui_on(void);
/* 1 when gui_init refused the display the game window would open on: it offers no picture mode
 * the window can show the game, its pause menu and its HUD in (#4545). gui_init named the stop
 * (DISPLAY_UNSUPPORTED and its stop event); the driver then ends the run before the game starts. */
int      gui_display_refused(void);
/* 1 when no presenter could open the game window and the launch needs one (SR_WINDOW_REQUIRED,
 * #5083). gui_init named the stop (WINDOW_UNAVAILABLE and its stop event); the driver then ends
 * the run before the game starts. */
int      gui_window_refused(void);
int      gui_interactive(void);                  /* 1 when a person is at a real window: not offscreen, headless or acceptance */
/* 1 when a system dialog (the message dialog, the savedata list) should wait on a person: one is
 * at a visible window that can draw it (dialog_ui.h dialog_ui_wanted; SR_DIALOG_UI). 0 in a
 * hidden, headless or automated run, which keeps the answer given at once. Makes the in-game UI
 * on first use. */
int      gui_dialog_host(void);
/* A short message from the runtime itself, for the person at the window: `head` (a caption)
 * over `text` (one or two sentences), in the top-right toast the player's own messages use, for
 * 3 s from its first shown picture. For a refusal the game is told about with a PSP error (a refused save, a protected disc
 * file that could not be read; #4850, #4948, #4939); the caller's own log line stays the record.
 * Any thread may call it. The SDL3/Vulkan presenter shows it, making the in-game UI on first use;
 * a run that cannot show it (hidden, headless, the GDI or offscreen presenter, no UI) says so in
 * one TOAST: line per message. Four messages wait at most; a fifth passes over the oldest. */
void     gui_toast(const char *head, const char *text);
/* Reads the mods SR_MODS names and says why one is not used (hle_io.c, iso_mods.c). Called once,
 * after gui_init and before the game's first instruction. */
#define SR_MODS_OFF_HEAD "Mods are off"
void     sr_mods_start(void);
/* 1 while this game's ad hoc session is connected to Online play or Local play: `what`, something
 * that would change the game, must not be switched on then (#5841). The refusal is logged by that
 * name and the player is told. 0, with nothing said, otherwise (hle_network.c). */
int      sr_net_refuses_during_session(const char *what);
/* 1 while the game is in a room of Online play or Local play, from the moment it asks for one until
 * it leaves or the lobby is lost: the others would wait for a game that stops (#5853). 0 for a game
 * that only looks for rooms, and for an ad hoc group with neither feature on. */
int      sr_net_in_room(void);
/* 1 once no room can follow the last one: the online session is over, or its lobby is lost. 0 in a
 * room and between two: a game leaves the lobby's group for the match's by itself, and the others wait
 * for it there. */
int      sr_net_rooms_over(void);
/* While the game is paused (SrPauseHost.paused_pass): ends its online play when Go offline or Online
 * play was turned to that in the launcher. The game hears of it when it goes on. */
void     sr_net_paused_look(void);
uint32_t gui_buttons(void);
uint32_t gui_consume_button_pulses(void);          /* after one PSP VBLANK sample: the pulses it cleared */
uint64_t gui_input_poll_ns(void);                  /* host clock of the last input poll (ace.h) */
/* Gamepad buttons that went down since the last call, as PSP button bits: the on-screen
 * keyboard's pad input (osk_overlay.h). Taken every VBLANK whether or not it is open. Returns 0
 * when no SDL3 presenter is up (the GDI and offscreen presenters have no SDL3 gamepad). */
uint32_t gui_pad_pulses_take(void);
void     gui_analog(uint8_t *lx, uint8_t *ly);   /* live left-stick (0..255, 128=centre) */
int      gui_stick_dead_zone(void);              /* the input profile's stick dead zone in centred
                                                    counts (ace_stick_host_counts); 0 without one */
int      gui_pad_present(void);                  /* 1 when a game controller is connected */
void     gui_ace_vblank(uint32_t vcount);        /* Ace Mode's smooth motion: a held frame's VBLANK */
/* The GPU presenter reports an accepted image that bypassed guest CPU bytes. */
void     sr_display_note_gpu_present(void);
/* Returns 1 only when the selected presenter accepted the validated frame. */
int      gui_present(uint32_t fbaddr, int fmt, uint32_t stride);
/* Shows the current picture again, when the window does not show a system dialog as it stands. It is no
 * frame of the title's: it takes no output slot, adds no pacing sleep, and reaches neither the
 * frame counts, the acceptance count, a capture nor the recording. Returns 1 when the window took
 * it, 0 when it is to be tried again. Only the SDL3/Vulkan window draws dialogs. */
int      gui_present_again(uint32_t fbaddr, int fmt, uint32_t stride);
void     gui_pump(void);                         /* service the window's pending events */
int      gui_headless_acceptance_requested(void);
int      gui_headless_acceptance_ready(void);
int      gui_headless_acceptance_complete(void);
uint32_t gui_headless_acceptance_presented_frames(void);
/* Runtime exit codes for a headless acceptance launch. The launcher reads them as
 * NK_LAUNCH_EXIT_ACCEPTANCE_* in src/core/nk_launch.h; the two sets must stay equal. */
#define SR_HEADLESS_ACCEPTANCE_EXIT_REACHED 42
#define SR_HEADLESS_ACCEPTANCE_EXIT_PRESENTER_UNAVAILABLE 43
#define SR_HEADLESS_ACCEPTANCE_EXIT_NOT_REACHED 44
/* The scheduler-run stop the window reports (#1377): an acceptance launch presented its frames,
 * or the person quit and sr_exit_request_stop_due says the run should end now. A quit request
 * never exits from inside the presenter; the scheduler returns and the driver tears down. */
int      gui_stop_requested(void);
/* 1 once the person asked to quit, whether or not the stop is due yet: a run the scheduler hands
 * back after that (a LoadExec from the guest's exit callback) is not continued. */
int      gui_quit_requested(void);
/* How often the window's graphics device was lost in this run (#5857), and the last loss in words
 * ("" before the first), for the crash report. */
unsigned gui_graphics_losses(const char **last);
/* Releases the presenter, the SR_PERF summary first; idempotent. The driver calls it once the
 * scheduler returns, and gui_init registers it with atexit for a run that ends otherwise. */
void     gui_shutdown(void);
/* 1 once SR_GE_CAPTURE_EXIT's capture was written (ge.c). After
 * ge_capture_exit_set_deferred(1) (the driver, for a scheduler run that polls it) the run stops
 * at the scheduler's next boundary; otherwise the capture exit leaves at once through exit(). */
int      ge_capture_exit_due(void);
void     ge_capture_exit_set_deferred(int deferred);
/* Optional stop request polled by sched_run between guest slices and by sr_yield, which
 * returns a lone running thread to the scheduler when it is set, as for a pause. The driver
 * points it at its stop check for a scheduler run (the window's, a GE capture's); NULL (the
 * default) never stops. */
extern int (*sr_sched_stop_requested)(void);

/* Player pause is a scheduler-context host stall. C9a owns the audio callbacks;
 * the window's presenter supplies the presenter, input claim and busy-reason callbacks. */
typedef enum {
    SR_PAUSE_FRAME_CONTINUE = 0,
    SR_PAUSE_FRAME_RESUME = 1
} SrPauseFrame;
typedef enum {
    SR_PAUSE_ACCEPTED = 0,
    SR_PAUSE_ALREADY,
    SR_PAUSE_REFUSED_NO_PRESENTER,
    SR_PAUSE_REFUSED_AUTOMATION,
    SR_PAUSE_REFUSED_KEYBOARD,
    SR_PAUSE_REFUSED_DIALOG,      /* the message dialog or the save list is open in the window */
    SR_PAUSE_REFUSED_STOPPING,
    SR_PAUSE_MENU_OVER_GAME       /* no pause: the menu opened and the game goes on (game_goes_on) */
} SrPauseVerdict;
typedef enum {
    SR_PAUSE_SRC_USER = 1,
    SR_PAUSE_SRC_PAD_LOST,
    SR_PAUSE_SRC_SCRIPT,
    SR_PAUSE_SRC_BACKGROUND,
    SR_PAUSE_SRC_FOCUS_LOST       /* the player went to another window (SR_PAUSE_IN_BACKGROUND) */
} SrPauseSource;
/* An interval of host time, [start_ns, end_ns), the app was away (SrPauseHost.take_away_periods). */
typedef struct SrAwayPeriod {
    uint64_t start_ns;
    uint64_t end_ns;
} SrAwayPeriod;
/* One game picture, in host time (SDL_GetTicksNS): handed over for the screen, and shown on it. */
typedef struct SrShown {
    uint64_t queued_ns;
    uint64_t shown_ns;
} SrShown;
/* The screen the window's pictures reach (SrPauseHost.take_shown). */
typedef struct SrScreen {
    uint64_t period_ns;   /* the refresh period its mode names; 0: no screen to pace by */
    uint32_t epoch;       /* changes with the screen, its mode and the swapchain */
    uint32_t room;        /* how many pictures can wait for it; one more is dropped. 0: not known */
} SrScreen;
typedef struct SrPauseHost {
    void (*audio_enter)(void);
    void (*audio_leave)(void);
    /* Test-script seam: nonzero once its pending audio stimulus is queued. */
    int (*script_ready)(void);
    /* Returns 0 or a refusal verdict: the keyboard is open, or the presenter is stopping. */
    int (*busy_reason)(void);
    void (*enter)(void);
    SrPauseFrame (*frame)(void);
    void (*leave)(void);
    /* The app can be away with or without a menu. Drain events while away and
     * once before releasing the menu's input claim, then recheck the state.
     * backgrounded() must turn 0 when the app is closed while away: no return
     * comes then, and the hold ends only with it (#5929). */
    int (*backgrounded)(void);
    void (*drain)(void);
    /* Moves the finished away periods into out[0..cap) and returns how many (each reported
     * once), whether or not backgrounded() showed them in between; the scheduler drops one
     * reported while a pause is open, which covers it. A period is [start_ns, end_ns) on the
     * host monotonic clock the scheduler reads (SDL_GetTicksNS with SDL3, CLOCK_MONOTONIC or the
     * performance counter without). One that a single poll took never begins before the end of the
     * poll before it, because the game ran until then. A trip over two polls is reported by the
     * second and begins at the edge the first one took. The scheduler excludes the union of these
     * intervals and of every held pump (#4335) from guest time, so a period that overlaps a hold is
     * counted once (#4515), and nothing before its last read of the clock (sched.c). */
    unsigned (*take_away_periods)(SrAwayPeriod *out, unsigned cap);
    /* A host pump the window system holds (#4335, sched_host_pump_held): audio_hold stops the
     * output device where it is, from inside the held pump, and audio_release restarts it once
     * the pump returns. Each returns 1 when the device did stop (is running again), 0 when it did
     * not; release is called only after a hold that stopped it, and a failed restart is tried once
     * more. Neither touches the queued audio or any guest state. Both or neither: a host that
     * supplies only one gets neither called. */
    int (*audio_hold)(void);
    int (*audio_release)(void);
    /* The menu over a running game (#5853). While game_goes_on answers 1, a person's request and a
     * lost controller stop nothing: menu_open shows the menu instead (1 when it is open, 0 when it
     * cannot be shown, which refuses the request), and guest time, sound and the network go on.
     * menu_frame then follows each of the scheduler's window pumps, about 60 a second while the
     * game runs, tracking room changes even with the menu closed. All three or none. An app in the
     * background and a scripted pause still stop the game. */
    int (*game_goes_on)(void);
    int (*menu_open)(SrPauseSource source);
    void (*menu_frame)(void);
    /* 1 while another room is possible: a pause the player going to
     * another window asked for just before it (SR_PAUSE_SRC_FOCUS_LOST, #5865) is then dropped,
     * without a menu. NULL: never. */
    int (*online_session)(void);
    /* Called on each pass of the pause loop, before its frame or while away: what must go on
     * although the guest stands still. It must not run guest code or wake a guest thread. */
    void (*paused_pass)(void);
    /* The pace of an Enhanced or Ace run on a 60 Hz screen (#5856, sched.c pace_follow_screen).
     * take_shown fills *screen and moves the game pictures shown on it since the last call into
     * out[0..cap), oldest first; it returns how many. audio_rate has the output play `rate` times
     * as fast, so that the sound keeps up with guest time. */
    unsigned (*take_shown)(SrShown *out, unsigned cap, SrScreen *screen);
    void (*audio_rate)(double rate);
} SrPauseHost;
extern const SrPauseHost *sr_sched_pause_host;
/* Called on every turn of an open pause, the app in the background included; NULL when nothing
 * needs it. An online ad hoc session keeps its connections with it (hle_network.c, #5661). It runs
 * no guest code and leaves guest memory and the clock alone. */
extern void (*sr_sched_pause_keep_alive)(void);
/* The window's pause presenter (src/rt/gui.c, C9b). gui_pause_presenter is 1 when the
 * SDL3/Vulkan window can draw the overlay; only then does the driver install enter, frame
 * and leave. busy_reason applies to every presenter. */
int          gui_pause_presenter(void);
int          gui_pause_busy_reason(void);
void         gui_pause_enter(void);
SrPauseFrame gui_pause_frame(void);
void         gui_pause_leave(void);
/* The same menu over a running game (SrPauseHost.menu_open and menu_frame).
 * menu_frame asks for a pause after sr_net_rooms_over stays true for two seconds. */
int          gui_running_menu_open(SrPauseSource source);
void         gui_running_menu_frame(void);
/* A player quit request notifies the guest's registered exit callback (src/rt/hle.c, #1392).
 * sr_exit_request_quit returns 1 while the guest has its bounded window to call
 * sceKernelExitGame, 0 when the player should exit now; sr_exit_request_expired is 1 once that
 * window has passed. sr_exit_request_stop_due is the player's stop decision at a scheduler
 * boundary: 0 while that window is open or a save the guest started is still running inside
 * it, 1 when the run should end now (#1377). */
int      sr_exit_request_quit(void);
int      sr_exit_request_expired(void);
int      sr_exit_request_stop_due(void);
/* 1 while the game has an ad hoc session open over Online play or Local play, in a room, between
 * two or hosting one: a pause would keep the others waiting or log this player out
 * (src/rt/hle_network.c). */
int      sr_hle_net_online_session(void);
SrPauseVerdict sched_pause_request(SrPauseSource source);
int      sched_pause_active(void);
/* The source of the pause requested or open now (the presenter opens on the controller
 * dialog for SR_PAUSE_SRC_PAD_LOST); meaningful while sched_pause_pending() is nonzero. */
SrPauseSource sched_pause_source(void);
int      sched_pause_pending(void);
uint64_t sched_pause_total_ns(void);
uint64_t sched_pause_count(void);                  /* pauses that have ended, window holds included */
/* Host event pumps (#4335): every call that pumps the window's events is bracketed by enter and
 * leave. held is called from inside a pump when the window system reports it holds the thread.
 * Guest pause accounting then runs from the outermost pump's entry to its return; audio can only
 * stop when the report arrives (SrPauseHost.audio_hold). A pump with no report is guest time. */
void     sched_host_pump_enter(void);
void     sched_host_pump_held(void);
void     sched_host_pump_leave(void);
uint32_t sr_display_vcount(void);

typedef uint32_t (*HleFn)(CpuState *s);
void     sr_hle_register(uint32_t nid, const char *name, HleFn fn);
void     sr_hle_init(void);     /* registers all built-in handlers (idempotent) */
/* Ace Mode's sas=sinc (src/rt/ace.h, #2054): SAS VAG voices mix through a band-limited
 * resampler. Host-only: voice state and timing are the authentic ones. 0 (the default) is
 * authentic. Returns 1 when a SAS mixer took the switch; a link without one (the headless
 * gate's stubs) returns 0, so the feature is never confirmed there. */
int      sr_hle_sas_set_band_limited(int on);
/* Ace Mode's peak=limit (src/rt/ace.h, #2137): the SAS mixer also keeps, for the host only, the
 * stereo sum of each grain the store saturates; the guest's bytes stay the PSP's. 0 (the default)
 * keeps nothing. Returns 1 when a SAS mixer took the switch, 0 in a link without one. */
int      sr_hle_sas_set_wide_mix(int on);
uint32_t sr_syscall(CpuState *s, uint32_t nid);
typedef struct SrLoadExecRequest {
    char guest_path[256];
    uint32_t arglen;
    uint8_t *args; /* host-owned copy; released by sr_hle_loadexec_release */
} SrLoadExecRequest;
int  sr_hle_loadexec_take(SrLoadExecRequest *out);
void sr_hle_loadexec_release(SrLoadExecRequest *request);
void sr_hle_loadexec_reset_guest_state(void);
int  sr_hle_loadexec_boot_module(const char *guest_path, uint32_t *entry_out,
                                 uint32_t *gp_out);
void sr_hle_loadexec_finish(void);
extern uint32_t sr_last_nid;
/* The import the running guest thread is inside. sr_last_nid is process-wide and outlives
 * the call, so it can name another thread's import or one that already returned; this pair is
 * scoped to the call instead. sr_syscall sets it around its handler and restores the outer
 * pair on return (a nested import inside a callback does not leak out), and the scheduler
 * (src/rt/sched.c) saves it per thread across switches. sr_import_active is 0 outside any
 * import. The flight recorder's thread snapshot reads it at each block. */
extern uint32_t sr_import_nid;
extern int sr_import_active;
/* The recorded service call the running thread is inside (flight_recorder.h SrServiceCall), scoped
 * and swapped as the pair above is; its id is 0 outside one and while the service class is off. */
extern SrServiceCall sr_service_call;

/* Late-import resolution contract (src/rt/hle.c, Track B). Runtime-loaded PRX exports are
 * published by module load through sr_hle_register_late_import(); dispatch() queries
 * sr_hle_resolve_late_import() on a lookup miss. Result meanings:
 *   0                    unresolved — caller falls back to its miss handling
 *   SR_HLE_LATE_BUILTIN  the id names a built-in HLE handler — trap into sr_syscall
 *   anything else        a rebased guest export address — dispatch to that target
 * The registry is protected by hle.c's spinlock; both calls are fiber/thread safe. */
#define SR_HLE_LATE_BUILTIN (UINT32_MAX - 1u)
int      sr_hle_register_late_import(uint32_t nid, uint32_t target);
uint32_t sr_hle_resolve_late_import(uint32_t nid);

/* Cooperative scheduler with preemptive yield points (src/rt/sched.c). The recompiled code
 * calls SR_YIELD at function entry and loop back-edges; when the scheduler is active and the
 * thread's timeslice runs out, it switches to another ready thread (Windows fibers). When the
 * scheduler is off (per-function differential, plain driver) SR_YIELD is a cheap no-op that
 * changes nothing, so it does not affect the existing trace verification. */
extern int     sr_sched_on;
/* Host-stack probe the scheduler installs when it owns the guest fibers
 * (sr_coro_stack_remaining). Defined in guest_interp.c, which every dispatcher
 * build links; harnesses without the scheduler leave it NULL and the dispatcher's
 * preflight stays off because sr_sched_on is 0 there. */
extern int   (*sr_dispatch_host_stack_remaining)(size_t *remaining_out);
/* The high end of the running stack, installed beside it (sr_coro_stack_top); may stay NULL. */
extern int   (*sr_dispatch_host_stack_top)(uintptr_t *top_out);
/* The same host-stack bound for direct compiled calls (#855). A `jal` to a known body is a
 * native C call that never enters the dispatcher, so codegen opens every body that makes such
 * a call with SR_HOST_STACK_CHECK; leaves and bodies whose calls all go through the dispatcher
 * need none, since every native recursion of generated code passes through one or the other.
 *
 * The hot path is one test of the body's frame address against sr_host_stack_window: frame
 * addresses on the running stack already known to leave the dispatcher's reserve. Frames in
 * [low, low + span] pass; {0, 0} passes nothing. A frame outside it calls
 * sr_host_stack_entry_slow (recomp.c), which takes the dispatcher's measurement: when the
 * stack is exhausted (or its bounds are unknown) the run stops at the dispatcher's named
 * boundary with the dispatcher's report; otherwise it refills the window for the running stack
 * and returns. The window spans one stack and is never an estimate, so a frame on any other
 * live stack falls outside it and refills it; the scheduler clears it when it creates a guest
 * stack, which may reuse the range of a released one. A plain global: guest code runs on one
 * OS thread (as for sr_tail_transfer). Defined in guest_interp.c. */
typedef struct {
    uintptr_t low;
    uintptr_t span;
} SrHostStackWindow;
extern SrHostStackWindow sr_host_stack_window;
void  sr_host_stack_entry_slow(uint32_t entry, uintptr_t frame);
#define SR_HOST_STACK_CHECK(entry) \
    SR_HOST_STACK_CHECK_FRAME((entry), (uintptr_t)__builtin_frame_address(0))
/* The same check for a frame address the caller supplies: the LLVM backend (#330) passes
 * its body's own frame (llvm.frameaddress) through src/rt/llvm_abi.c. */
#define SR_HOST_STACK_CHECK_FRAME(entry, frame) do { \
    uintptr_t _sr_frame = (frame); \
    if (__builtin_expect(_sr_frame - sr_host_stack_window.low > sr_host_stack_window.span, 0)) \
        sr_host_stack_entry_slow((entry), _sr_frame); \
} while (0)
static inline void sr_host_stack_window_clear(void) {
    sr_host_stack_window.low = 0;
    sr_host_stack_window.span = 0;
}
extern atomic_int_least32_t sr_timeslice;
extern atomic_int_least32_t sr_preempt_due;  /* the preemption timer's edge; see below */
void sr_yield(CpuState *s);
#ifndef __cplusplus
/* One yield point's count of the slice; nonzero when the point must enter sr_yield (#3983).
 *
 * Only the runtime thread runs guest code, so only it counts: a relaxed load and store do it
 * with plain instructions, where a locked read-modify-write cost a lock prefix on x86-64, a
 * helper call per yield point on arm64 (outline atomics) and a retry loop without LSE. The
 * count reaches zero at exactly the yield point it did then. The one writer from another
 * thread, the preemption timer (sched_preempt_timer_check), stores 1 to end the slice and
 * raises sr_preempt_due with it; a racing count can overwrite the 1 but not the flag, which
 * sr_yield lowers on entry, so the timer's edge still reaches the next yield point. */
static inline int sr_slice_tick(void) {
    const int32_t left = (int32_t)atomic_load_explicit(&sr_timeslice, memory_order_relaxed) - 1;
    atomic_store_explicit(&sr_timeslice, left, memory_order_relaxed);
    return left <= 0 || atomic_load_explicit(&sr_preempt_due, memory_order_relaxed) != 0;
}
#endif
/* Returns 1 if the host wall-clock has crossed the vblank quantum since the last vblank
 * delivery. Defined in sched.c; safe to call from anywhere reactive. Used by SR_YIELD to
 * force a premature slice expiry when the recomp-emitted yield cadence is too sparse to
 * keep the engine vblank callback chain alive (e.g. during a busy-wait on a guest latch). */
int sr_vblank_quantum_due(void);
/* True when guest time is deterministic (SR_DETERMINISTIC_CLOCK, #2037): a function of the guest's
 * own work, never of the host clock. The RTC then starts at a fixed date. */
int sched_clock_deterministic(void);
/* Fast forward (docs/ENHANCEMENT_CONTRACT.md section 10.15). While the game window's keys ask
 * for it (ace_ff_requested(), ace.h) in an Enhanced or Ace run on the paced clock, guest time,
 * VBLANKs and timed waits run at the chosen multiple of the host clock's rate, and the
 * host audio device is given no audio. It is off during the pause and in an online room
 * (ace_online_room, ace.h), and it never runs in an Authentic run or under the deterministic or
 * turbo clocks: there the keys change nothing and pacing is as before. The scheduler applies a
 * change at its next VBLANK. */
#define SCHED_FAST_FORWARD_SPEED 3u   /* the default; SR_FAST_FORWARD_SPEED chooses MIN to MAX */
#define SCHED_FAST_FORWARD_MIN 2u
#define SCHED_FAST_FORWARD_MAX 8u
/* 1 while guest time runs fast. */
int sched_fast_forward_on(void);
/* The speed guest time runs at: 1, or the fast-forward speed. */
uint32_t sched_fast_forward_speed(void);
/* How many times fast forward has started in this run (0 before the first). */
uint32_t sched_fast_forward_epoch(void);
/* Automatic disc-load fast-forward. Activity is recorded by the guest I/O,
 * controller and audio boundaries, on the scheduler's thread. */
#define SCHED_AUTO_LOAD_SPEED 16u
void sched_auto_load_disc_read(void);
void sched_auto_load_input(int active);
void sched_auto_load_host_input(uint32_t buttons, uint8_t lx, uint8_t ly);
void sched_auto_load_audible(void);
void sched_auto_load_quit(void);
void sched_auto_load_audio_hooks(int (*silent)(void), void (*transition)(int active));
int sched_auto_load_enabled(void);
int sched_auto_load_active(void);
extern int g_prof_enabled;
void sr_profile_init(void);
void sr_profile_dump(void);
/* The end-of-run SR_PROFILE dump, printed once: from atexit, and from every hard exit (_Exit)
 * that skips atexit, such as SR_EXIT_AT_VBLANK. A no-op when profiling is off. The periodic
 * SR_PROFILE_DUMP_VBLANKS dumps call sr_profile_dump. */
void sr_profile_dump_final(void);
void sr_profile_block(uint32_t target_pc);
/* The blocks entered most often since SR_PROFILE turned the counts on, most first (equal counts by
 * address), for the pause menu's Profile page (#314). Writes up to `max` and returns how many;
 * *total gets the entries of every counted block. 0, and a total of 0, with profiling off. Reads
 * the whole table: call it on the scheduler thread while the guest is stopped. */
typedef struct SrProfBlock {
    uint32_t pc;
    uint64_t count;
} SrProfBlock;
unsigned sr_profile_top_blocks(SrProfBlock *out, unsigned max, uint64_t *total);
/* Test accessors: defined only in SR_PROFILER_SELFTEST builds (recomp.c), but
 * declared unconditionally so no translation unit ever sees an implicit
 * declaration under any flag combination. */
void sr_profile_test_reset(void);
uint64_t sr_profile_test_block_count(uint32_t pc);
uint64_t sr_profile_test_lookup_drops(void);

#ifdef SR_VERIFY
#define SR_VERIFY_NOTE_YIELD() sr_verify_note_preempt("yield")
#else
#define SR_VERIFY_NOTE_YIELD() ((void)0)
#endif

/* The preemption point alone, with no SR_PROFILE block count: for a site whose pc is not a
 * block entry, such as the dispatch core, where s->pc is the last return or yield point and
 * the entered body's own entry SR_YIELD counts the block, and for the interpreter's loop edges,
 * which run no generated block. */
#define SR_YIELD_UNPROFILED(s, target_pc) do { \
    if (__builtin_expect(sr_sched_on, 1)) { \
        if (sr_slice_tick()) { \
            (s)->pc = (target_pc); \
            SR_VERIFY_NOTE_YIELD(); \
            sr_yield(s); \
        } \
    } \
} while (0)

#define SR_YIELD(s, target_pc) do { \
    if (__builtin_expect(g_prof_enabled, 0)) { \
        sr_profile_block(target_pc); \
    } \
    if (__builtin_expect(sr_sched_on, 1)) { \
        if (sr_slice_tick()) { \
            (s)->pc = (target_pc); \
            SR_VERIFY_NOTE_YIELD(); \
            sr_yield(s); \
        } \
    } \
} while (0)

/* SR_YIELD for a state-resumable body (codegen.py --state-resume, #2172): the same count and
 * the same s->pc, and around sr_yield the body records the point it continues at. */
#define SR_YIELD_PARK(s, site_pc, body, resume_pc, kind, sp_entry) do { \
    if (__builtin_expect(g_prof_enabled, 0)) { \
        sr_profile_block(site_pc); \
    } \
    if (__builtin_expect(sr_sched_on, 1)) { \
        if (sr_slice_tick()) { \
            (s)->pc = (site_pc); \
            SR_VERIFY_NOTE_YIELD(); \
            sr_resume_park((s), (body), (resume_pc), (kind), (sp_entry)); \
            sr_yield(s); \
            sr_resume_unpark(s); \
        } \
    } \
} while (0)
/* The first statement of a state-resumable body: a resume (or sr_resume_validate's question)
 * goes to the body's switch instead, before the host-stack check and the entry yield, so it
 * counts no yield point the uninterrupted run did not count and validating runs nothing that
 * could stop the process. The switch makes the host-stack check for a real resume. */
#define SR_STATE_RESUME_TEST() do { \
    if (__builtin_expect(sr_resume_request != NULL, 0)) goto _nk_resume; \
} while (0)
/* The entry yield of a state-resumable body. */
#define SR_STATE_ENTRY(s, body) \
    SR_YIELD_PARK((s), (body), (body), (body), SR_RESUME_POINT_ENTRY, (s)->r[29])



/* Scheduler API used by the thread HLE handlers and the driver. */
#define SCHED_INTR_VBLANK 0x00000001u /* coalescing display source */
#define SCHED_INTR_GE     0x00000002u /* reserved GE source; retained until its handler lands */

/* Extracted-data census preparation (src/rt/hle.c). The driver calls this ONCE
 * on the startup thread AFTER configuration is final and BEFORE gui_init,
 * sched_init, or any guest execution: the cold index must never begin from a
 * guest HLE call. Returns a terminal SR_DATA_STATE_* value (READY, FAILED, or
 * DISABLED); guest-time lookups consume terminal states only. */
int sr_host_data_prepare(void);
size_t sr_host_data_entry_count(void);      /* valid after READY */

void     sched_init(CpuState *cpu);                 /* CpuState the running thread reads/writes */
void     sched_preempt_timer_start(void);          /* paced runs: a stronger due thread preempts at once; asks for high host priority (#1296) */
void     sched_host_thread_end(void);              /* the run's end, same thread: leaves the MMCSS task the start joined (#4275) */
void     sched_preempt_timer_stop(void);           /* ends and joins its host thread; harmless without one. A start after a stop brings no timer back. */
int      sched_reset_for_loadexec(void);            /* retire the old guest threads after scheduler return */
void     sched_set_guest_process_gp(uint32_t gp);    /* seed the replacement program's initial $gp */
/* The module-start thread sched_run creates: priority, stack size (0 = the 256 KiB default),
 * attribute, name and $gp, as the module manager creates it from the module's record. */
void     sched_set_module_start_thread(int priority, uint32_t stack_size, uint32_t attr,
                                       const char *name, uint32_t gp);
uint32_t sched_create_thread(uint32_t entry, int priority, uint32_t stack_size);
uint32_t sched_create_thread_ex(uint32_t entry, int priority, uint32_t stack_size,
                                uint32_t attr, const char *name);
/* The thread's entry is a guest code pointer (sceKernelCreateThread), not loader-known. */
void     sched_mark_code_pointer_entry(uint32_t uid);
/* HLE service threads (#1139): a kernel thread whose body is a host function, for a firmware
 * library that runs a thread of its own. Created and started with the kernel's user-thread
 * checks (priority 8..0x77: ILLEGAL_PRIORITY; stack under 0x200: ILLEGAL_STACK_SIZE); returns
 * its UID or the kernel error. The body runs on the thread with that thread's CpuState and may
 * call guest code; when it returns, the thread exits and is deleted. */
typedef void (*SrSchedServiceBody)(CpuState *cpu, void *arg);
uint32_t sched_create_service_thread(const char *name, int priority, uint32_t stack_size,
                                     SrSchedServiceBody body, void *arg);
/* On the service thread: wait until guest time deadline_us (UINT64_MAX: no deadline) or a kick. */
void     sched_service_wait(uint64_t deadline_us);
/* From any thread: end the service thread's wait now, or make its next wait return at once. */
void     sched_service_kick(uint32_t uid);
uint32_t sched_start_thread(uint32_t uid, uint32_t arglen, uint32_t argp);
int      sched_thread_set_gp(uint32_t uid, uint32_t gp);
int      sched_module_range_busy(uint32_t start, uint32_t end, uint32_t ignored_uid);
typedef void (*SrSchedThreadExitHook)(uint32_t uid);
void     sched_set_thread_exit_hook(SrSchedThreadExitHook hook);
/* Called when a timed object wait expires, with the object's uid, before any thread runs: a
 * thread queued behind the expired one may be served now. It readies threads, never switches. */
typedef void (*SrSchedWaitExpiredHook)(uint32_t object);
void     sched_set_wait_expired_hook(SrSchedWaitExpiredHook hook);
/* Watchdog thread-dump detail: hle.c names the kernel object an object wait is on (returns
 * 0 when no object has the uid) and the NID of an import; sr_syscall reports each import's
 * return on the current thread. */
typedef int (*SrSchedWaitDescriber)(uint32_t thread_uid, uint32_t obj, char *out, size_t cap);
typedef const char *(*SrSchedNidNamer)(uint32_t nid);
void     sched_set_watchdog_describers(SrSchedWaitDescriber describe, SrSchedNidNamer name);
void     sched_note_import_return(uint32_t nid, uint32_t ret);
/* Opt-in GE completion timing (hle.c, SR_GE_TIMING): the earliest guest-time deadline of a
 * list the modelled GE is still drawing (SCHED_WAIT_FOREVER-style UINT64_MAX when none), and
 * the interrupt-service step that completes every due list.  With no hooks registered --
 * every build that does not link hle.c -- the scheduler behaves as before. */
typedef uint64_t (*SrSchedGeNextDeadline)(void);
typedef void (*SrSchedGeServiceDue)(void);
void     sched_set_ge_timing_hooks(SrSchedGeNextDeadline next_deadline, SrSchedGeServiceDue service_due);
/* GE finish callbacks waiting for an interrupt to be taken (hle_route.c): the step that runs
 * every waiting one, called after each owed VBLANK episode before the next one.  NULL: not
 * called. */
void     sched_set_ge_waiting_hook(SrSchedGeServiceDue deliver_waiting);
/* VTimer handlers (hle.c): the earliest guest-time deadline of a running VTimer with a
 * handler (UINT64_MAX when none), the list of the handlers due now (at most `max`; returns how
 * many it wrote), and the interrupt-service step that runs one due handler once: the timer `uid`,
 * or the most overdue one for uid 0.  With no hooks registered the scheduler behaves as before. */
#define SR_SCHED_VTIMER_DUE_MAX 64u
typedef struct {
    uint64_t deadline;
    uint32_t uid;
} SrSchedVtimerDue;
typedef uint64_t (*SrSchedVtimerNextDeadline)(void);
typedef unsigned (*SrSchedVtimerListDue)(SrSchedVtimerDue *out, unsigned max);
typedef void (*SrSchedVtimerServiceOne)(uint32_t uid);
void     sched_set_vtimer_hooks(SrSchedVtimerNextDeadline next_deadline,
                                SrSchedVtimerListDue list_due,
                                SrSchedVtimerServiceOne service_one);
/* hle.c's user-partition overlap test: sched.c refuses a thread stack range it reports. */
typedef int (*SrSchedStackRangeRefusal)(uint32_t base, uint32_t end);
void     sched_set_stack_range_refusal(SrSchedStackRangeRefusal refusal);
/* hle.c's free blocks below the user partition's bump pointer: when no range above it holds a
 * new thread stack, sched.c takes the highest such block that does (carved from its top) and
 * gives it back to the partition when the thread is deleted. */
typedef int (*SrSchedPartitionHoleAlloc)(uint32_t size, uint32_t *base_out);
typedef void (*SrSchedPartitionHoleRelease)(uint32_t base, uint32_t size);
void     sched_set_partition_hole_allocator(SrSchedPartitionHoleAlloc alloc,
                                            SrSchedPartitionHoleRelease release);
int      sched_guest_stack_overlaps(uint32_t base, uint32_t end);   /* any live thread stack */
CpuState *sr_cpu_for_callbacks(void);               /* the CpuState guest callbacks run on */
void     sched_dump_threads(void);                  /* the watchdog's thread table, to stderr */
/* The scheduler's state for the player-facing stall events (BOOT_EVENT phase=stalled). The
 * first four counts are the event's original fields. A thread that never blocks is RUNNING,
 * in none of them (#2875), so `running` counts it and the busy_* fields name it: its uid and
 * priority, the last import it finished, that import's return value, and how many times in a
 * row it returned that value. */
#define SR_SCHED_SUMMARY_IMPORT_MAX 48
typedef struct SrSchedWatchdogSummary {
    uint32_t ready, delay, wait, spin;
    uint32_t running;
    int      busy_valid;                 /* busy_* below name the running thread */
    uint32_t busy_uid;
    int      busy_priority;
    int      busy_import_valid;          /* the thread has finished an import */
    char     busy_import[SR_SCHED_SUMMARY_IMPORT_MAX];   /* one token, no spaces */
    uint32_t busy_import_ret;
    uint32_t busy_import_repeats;
} SrSchedWatchdogSummary;
/* Fills *out and starts a new spin-observation window (`spin` counts observations since the
 * previous call). */
void     sched_watchdog_summary(SrSchedWatchdogSummary *out);
/* The summary as the stall events print it: "ready=R delay=D wait=W spin=S running=N", then,
 * when a thread is running, " busy_uid=0x.. busy_pri=P busy_import=NAME busy_import_ret=0x..
 * busy_repeats=K" (busy_import=- with ret 0 and repeats 0 before its first import). The original
 * fields keep their names and order so parsers of the older line still read them. Returns
 * snprintf's count. */
int      sched_watchdog_summary_format(const SrSchedWatchdogSummary *summary, char *out,
                                       size_t cap);
/* Callback and VBLANK service hle.c provides to the scheduler. */
int      sr_thread_has_pending_callbacks(uint32_t thread_uid);
int      sr_thread_dispatch_callbacks(void);
int      sr_vblank_dispatch_registered(void);
void     sr_vblank_tick(void);
/* Asked inside sr_vblank_tick: whether another VBLANK of the same catch-up follows before any
 * guest thread runs (#5637). */
int      sched_vblank_more_owed(void);
#if defined(__3DS__) || defined(SR_HLE_THREAD_SELFTEST)
/* Exact software scanout observation within the current VBLANK service batch. */
int      sched_scanout_batch_clean(void);
void     sched_scanout_mark_clean(void);
void     sched_scanout_invalidate(void);
#endif
/* The buttons of the newest pad sample (hle_input.c): the state latched at the last VBLANK,
 * which every sample the guest reads until the next one carries, unless late pad sampling
 * (ace.h, pad=late) has refreshed that sample since (ctrl_refresh_newest). The cheats read it at
 * the VBLANK itself, right after the latch (cheats.h). */
uint32_t sr_ctrl_live_buttons(void);
/* The guest VBLANK count (hle.c) and the host audio backend's statistics dump. */
uint32_t sr_audio_vbl(void);
int      sr_audio_init(void);
int      sr_audio_queued(int ch);
int      sr_audio_host_pull_frames(void);
/* Host refill window in 44100 Hz mixer frames. Zero restores the display-period default. */
void     sr_audio_set_latency_frames(uint16_t frames);
void     sr_audio_dump_stats(void);
void     sr_audio_dump_finish(void);
void     sr_audio_cleanup(void);                   /* close the host device even on an immediate exit */
int      sched_guest_thread_running(void);
void     sched_request_guest_reset(void);
void     sched_exit_current(int32_t status);        /* non-delete exit; normalize signed-negative status */
void     sched_exit_current_unchecked(int32_t status); /* raw status for non-ThreadMan teardown */
void     sched_exit_current_delete(int32_t status); /* current thread exits and deletes its object */
/* PSP interrupt suspension also suppresses preemption on the single CPU.  Retail
 * newlib relies on this around every mutation of its global malloc-bin state. */
uint32_t sched_suspend_interrupts(void);             /* returns previous enabled state */
void     sched_resume_interrupts(uint32_t state);    /* restores a prior state */
int      sched_interrupts_enabled(void);
uint32_t sched_suspend_dispatch(void);              /* sceKernelSuspendDispatchThread */
uint32_t sched_resume_dispatch(uint32_t state);     /* sceKernelResumeDispatchThread */
int      sched_dispatch_enabled(void);
int      sched_current_suspended_dispatch(void);    /* 1 when dispatch is off and the running thread turned it off */
/* State-only query: interrupts enabled AND dispatch enabled. Carries no policy --
 * each blocking handler asks it at its own point, after its own validation. See the
 * definition in sched.c for why a universal pre-handler gate is ruled out. */
int      sched_wait_permitted(void);
int      sched_current_has_pending_wakeup(void);        /* banked sceKernelWakeupThread count */
int      sched_current_join_result_pending(uint32_t uid); /* non-consuming join-result peek */
void     sched_raise_interrupt(uint32_t source);     /* latch source; delivery occurs at a scheduler boundary */
uint32_t sched_pending_interrupts(void);             /* source bits not yet serviced */
void     sched_delay_current(uint64_t usec);        /* block current thread for usec */
/* sched_delay_current(), but the wait cannot end inside the scheduling decision its own block
 * causes: when another thread is ready then, of any priority, that thread is dispatched first.
 * For the Ace load skip (nk_ace_load_skip_wait); see the definition in sched.c. */
void     sched_delay_current_dispatching(uint64_t usec);
/* sceKernelDelayThread[CB]'s own delay: 1 + the result when sceKernelReleaseWaitThread ended it
 * (sched_release_thread_delay), 0 when it ran its course. */
int      sched_delay_thread_current(uint64_t usec, uint32_t *result_out);
int      sched_release_thread_delay(uint32_t thread_uid, uint32_t result);
void     sched_preempt(void);                       /* yield now if a higher-priority thread is ready */
/* Set by the preemption timer when a stronger thread's deadline comes. A long HLE call polls it
 * between units of work and, where the thread that runs cannot reach the call's own state (for
 * a SAVE, its savedata state), calls sched_preempt_point(): that thread then runs inside the
 * call, as it would on the PSP (#1296). Callers: the GE list run, and a savedata SAVE, which
 * refuses another savedata call while parked and is released if its thread ends (savedata.c). */
extern atomic_int_least32_t sr_preempt_due;
void     sched_preempt_point(void);
void     sched_block_on(uint32_t obj);              /* block current thread until sched_wake(obj) */
/* Host work a guest thread waits for (#2361, sched.c): a host call that would block the
 * scheduler's thread runs on one worker thread instead, and the guest thread that asked waits in
 * the scheduler until it is done, so the other threads run meanwhile. usable is true only in a
 * paced run, on a guest thread that may wait; otherwise the caller makes its call itself. run
 * must not touch guest state. The submitter finishes a done item; if its thread ends first the
 * item is abandoned, and drop (may be NULL) releases ctx once the call has returned or
 * been cancelled at shutdown. A cancelled item has no result and may only be abandoned. */
typedef struct SrHostWork SrHostWork;
typedef void (*SrHostWorkFn)(void *ctx);
int      sched_host_work_usable(void);
void     sched_host_work_stop(void);                /* join after the current call and cancel queued calls; on the worker: only cancel */
SrHostWork *sched_host_work_submit(SrHostWorkFn run, SrHostWorkFn drop, void *ctx);   /* NULL: make the call yourself */
int      sched_host_work_done(SrHostWork *work);
uint64_t sched_host_work_finish(SrHostWork *work);    /* after done: releases the item, not ctx; the host ns run took */
void     sched_host_work_abandon(SrHostWork *work);   /* the waiting thread ended */
void     sched_wait_vblank_start(void);             /* sceDisplayWaitVblankStart: always block to the next vblank start edge */
int      sched_wait_vblank(void);                   /* sceDisplayWaitVblank: 1 if already inside the vblank interval (no block), else blocks and returns 0 */
int      sched_wait_vblank_periods(uint32_t periods, int callbacks); /* sceDisplayWaitVblankStartMulti[CB]: `periods` after the thread's last vblank wait, at least one; -1 without a current thread */
int      sched_wait_vblank_cb(int wait_start);       /* callback-aware display wait; wait_start selects WaitVblankStart semantics */
int      sched_block_on_timeout(uint32_t obj, uint32_t usec);  /* returns 1 if timed out */
void     sched_wake(uint32_t obj);                  /* ready all threads blocked on obj */
void     sched_wake_with_result(uint32_t obj, uint32_t result); /* sched_wake + a wait result */
int      sched_take_wake_result(uint32_t *result_out); /* 1 + code when a wake result is pending, else 0 */
int      sched_count_waiters(uint32_t obj);         /* threads currently blocked on obj */
int      sched_wake_one_object_waiter_with_result(uint32_t thread_uid, uint32_t result);
int      sched_wake_waiter_of_object_with_result(uint32_t obj, uint32_t thread_uid, uint32_t result);
int      sched_wake_one_object_waiter(uint32_t obj, uint32_t thread_uid); /* ready single thread blocked on obj */
/* Device transfer channel (#303): begin starts the current thread's transfer of
 * duration_us guest microseconds (0 when another thread holds the channel, waiters are
 * queued ahead, or no thread is current). At the deadline the scheduler wakes the owner
 * and hands the channel to the oldest queued waiter (enqueue), which then holds it
 * reserved (granted) until it begins its own transfer. pending is 1 while the channel is
 * held, by an open window or a reservation. */
int      sched_transfer_begin(uint32_t obj, uint32_t duration_us);
int      sched_transfer_pending(uint32_t obj, uint32_t *owner_uid);
int      sched_transfer_granted(uint32_t obj);   /* reserved for the current thread */
int      sched_transfer_enqueue(uint32_t obj);   /* the current thread waits for the channel */
/* Semantic wait lifetime, independent of SrCoro's executable stack. Only the
 * innermost block attaches to the TCB; callback-parked parents remain live.
 * Detach hooks are object policy and MUST NOT preempt during owner teardown. */
typedef uint64_t SrWaitHandle;
typedef int (*SrWaitDetach)(SrWaitHandle handle, uint32_t object);
typedef enum {
    SR_WAIT_EXECUTING, SR_WAIT_CALLBACK, SR_WAIT_BLOCKED,
    SR_WAIT_NOTIFIED, SR_WAIT_TERMINAL
} SrWaitState;
SrWaitHandle sched_wait_begin(uint32_t object, uint64_t deadline, int callback_enabled,
                              SrWaitDetach detach);
int      sched_wait_block(SrWaitHandle handle, uint32_t remaining, int timed);
void     sched_wait_callback(SrWaitHandle handle, int active);
int      sched_wait_state(SrWaitHandle handle, SrWaitState *state, uint32_t *owner);
int      sched_wait_notify(SrWaitHandle handle); /* notification, not an object grant */
int      sched_wait_complete(SrWaitHandle handle, uint32_t result); /* exact invocation, including callback parents */
SrWaitHandle sched_wait_begin_join(uint32_t target, uint64_t deadline, int callback_enabled);
int      sched_wait_take_result(SrWaitHandle handle, uint32_t *result);
uint32_t sched_wait_time_left(SrWaitHandle handle); /* at the end of the last block */
int      sched_thread_waits_cb_join(uint32_t uid);
int      sched_wait_finish(SrWaitHandle handle); /* returns notifications; caller owns preemption */
void     sched_wait_cancel_object(uint32_t object, uint32_t result);
void     sched_set_current_wait_kind(int kind); /* latch Refer waitType before blocking */
int      sched_is_intr_context(void);               /* 1 if running in interrupt context, 0 otherwise */
typedef struct { int cur, servicing; } SrSchedHandlerFrame;
SrSchedHandlerFrame sched_interrupt_handler_enter(void); /* run a guest handler as an interrupt episode... */
void     sched_interrupt_handler_leave(SrSchedHandlerFrame frame); /* ...and back; the caller owns preemption */
int      sched_servicing_interrupts(void);          /* 1 inside an interrupt episode (handlers run with the CPU's interrupts off on a PSP) */
void     sr_hle_release_thread_resources(uint32_t thread_uid); /* release HLE resources on thread teardown */
/* Wait-object ids shared between hle.c (wait side) and sched.c (thread-dump side). */
#define CTRL_WAIT_OBJ 0xC471D000u                   /* sceCtrl blocking reads park on this object */
uint64_t sched_vtime_us(void);
/* Late pad sampling (ace.h): the host clock, one VBLANK period on it, and the host time of the
 * next VBLANK source event, never more than one period after the last VBLANK latch (0 when
 * VBLANKs are not paced to the host clock or none has been latched). */
uint64_t sched_host_now_ns(void);
uint64_t sched_vblank_period_ns(void);
uint64_t sched_vblank_deadline_ns(void);
uint64_t sched_vtime_deadline_after(uint64_t delta); /* saturating guest-time deadline */
void     sched_vtime_refresh(void);
/* Display scanout observations derived from the same monotonic guest timeline.  The
 * 59.94-Hz frame phase is rational (60000/1001), so repeated reads are stable and
 * elapsed scheduler time—not HLE call count—advances the HCOUNT source. */
uint32_t sched_display_current_hcount(void);
uint32_t sched_display_accumulated_hcount(void);
int      sched_display_is_vblank(void);
int      sched_display_is_vsync(void);
/* Advance guest-visible VCOUNT by the number of elapsed display periods the
 * scheduler source just latched.  This is display-period accounting, deliberately
 * separate from deliver_vblank()/sr_vblank_tick(), which runs once per serviced
 * source event and owns framebuffer/interrupt/callback side effects. */
void     sr_display_advance_vcount(uint32_t elapsed_periods);
/* Periodic VCOUNT windows (statistics windows, periodic dumps, cadence logs).
 *
 * Because VCOUNT advances by every elapsed period at the source latch while the
 * per-episode tick runs once per serviced event, consecutive ticks can step over a
 * multiple of `period` (59 -> 61 when the host was late by more than one display
 * period) or observe the same VCOUNT more than once (61, 61 while a coalesced batch
 * is serviced).  An exact-modulus test (`vcount % period == 0`) therefore skips a
 * boundary in the first case and repeats it in the second.  This reports each
 * boundary CROSSING exactly once: it returns 1 on the first call whose `vcount` lies
 * in a later window than `*last_window` and records that window.  Window 0 counts
 * as already seen, so the first report is at the first VCOUNT >= period; a jump over
 * several boundaries is one report.  `*last_window` starts at 0 and VCOUNT is
 * monotonic for the life of the process. */
static inline int sr_vcount_window_crossed(uint32_t vcount, uint32_t period,
                                           uint32_t *last_window) {
    if (!period || !last_window) return 0;
    uint32_t window = vcount / period;
    if (window <= *last_window) return 0;
    *last_window = window;
    return 1;
}
void     sched_set_current_cb_wait(int cb_wait);    /* mark running thread as callback-waiting */
void     sched_wake_callbacks(uint32_t thread_uid); /* wake thread waiting in CB-wait */
void     sched_current_callback_enter(void);         /* the running thread starts a callback body */
void     sched_current_callback_leave(void);         /* ... and returned from it */
int      sched_current_in_callback(void);            /* 1 while the running thread is inside one */
uint32_t sched_thread_sleep(void);                  /* sceKernelSleepThread (wakeup-count); 0 or a release result */
uint32_t sched_thread_sleep_cb(void);               /* sceKernelSleepThreadCB (wakeup-count); 0 or a release result */
uint32_t sched_thread_wakeup(uint32_t uid);         /* sceKernelWakeupThread (banks if not asleep) */
uint32_t sched_set_priority(uint32_t uid, int priority);   /* sceKernelChangeThreadPriority */
uint32_t sched_change_current_thread_attr(uint32_t clear_mask, uint32_t set_mask); /* sceKernelChangeCurrentThreadAttr */
uint32_t sched_terminate_thread(uint32_t uid);      /* sceKernelTerminateThread */
uint32_t sched_suspend_thread(uint32_t uid);        /* sceKernelSuspendThread */
uint32_t sched_resume_thread(uint32_t uid);         /* sceKernelResumeThread */
uint32_t sched_rotate_thread_ready_queue(int priority); /* sceKernelRotateThreadReadyQueue; 0 = caller's priority */
uint32_t sched_alarm_info(uint32_t uid, uint32_t words[5]);
uint32_t sched_alarm_set(uint64_t clock_us, uint32_t handler, uint32_t common); /* sceKernelSetAlarm: UID, or an error >= 0x80000000 */
uint32_t sched_alarm_cancel(uint32_t uid);          /* sceKernelCancelAlarm; 0 or UNKNOWN_ALMID */
uint32_t sched_delete_thread(uint32_t uid);          /* sceKernelDeleteThread object removal */
int      sched_thread_cancel_wakeup(uint32_t uid);  /* sceKernelCancelWakeupThread; uid 0=current */
/* Thread role identity.
 *
 * A role UID is an OUTCOME of allocation, never configuration: the scheduler records
 * whichever UID the allocator happened to give the thread that took the role. UIDs are
 * handed out from 0x110 upward, so any plausible-looking UID is also an ordinary UID --
 * which is why "no role" must be represented structurally rather than by a numeric
 * default. SR_ROLE_UID_NONE is that representation, and sr_alloc_uid() never returns it.
 *
 * Read a role UID with the accessors below only when you want the number itself (a
 * diagnostic label, a table key). To ask "is this thread the worker?", use the
 * predicates: they fail closed on an uncaptured role, and they never treat UID 0 --
 * PSP's "current thread" / "no thread" value -- as a captured role. */
#define SR_ROLE_UID_NONE 0xFFFFFFFFu

uint32_t sched_root_uid(void);                      /* captured root UID, or SR_ROLE_UID_NONE */
uint32_t sched_worker_uid(void);                    /* captured worker UID, or SR_ROLE_UID_NONE */
uint32_t sched_launcher_uid(void);                  /* captured launcher UID, or SR_ROLE_UID_NONE */
int      sched_role_uid_captured(uint32_t role_uid);/* 1 when a role accessor returned a real UID */
int      sched_uid_is_root(uint32_t uid);           /* fail-closed role tests: 0 when uncaptured */
int      sched_uid_is_worker(uint32_t uid);
int      sched_uid_is_launcher(uint32_t uid);
int      sched_current_is_worker(void);             /* 0 when there is no current thread */
int      sched_current_is_launcher(void);
typedef struct SrThreadRunStatus {
    uint32_t size;
    uint32_t status;
    uint32_t currentPriority;
    uint32_t waitType;
    uint32_t waitId;
    uint32_t wakeupCount;
    uint32_t runClocksLow;
    uint32_t runClocksHigh;
    uint32_t intrPreemptCount;
    uint32_t threadPreemptCount;
    uint32_t releaseCount;
} SrThreadRunStatus;
int      sched_thread_run_status(uint32_t uid, SrThreadRunStatus *out);
typedef struct SrThreadInfo {
    uint32_t size;
    char name[32];
    uint32_t attr;
    uint32_t status;
    uint32_t entry;
    uint32_t stack;
    uint32_t stackSize;
    uint32_t gpReg;
    uint32_t initPriority;
    uint32_t currentPriority;
    uint32_t waitType;
    uint32_t waitId;
    uint32_t wakeupCount;
    uint32_t exitStatus;
    uint32_t runClocksLow;
    uint32_t runClocksHigh;
    uint32_t intrPreemptCount;
    uint32_t threadPreemptCount;
    uint32_t releaseCount;
} SrThreadInfo;
int      sched_thread_info(uint32_t uid, SrThreadInfo *out);
/* sceKernelGetThreadmanIdList list classes: the public PSPSDK SceKernelIdListType values
 * (pspthreadman.h). Which other values a PSP accepts is UNMEASURED. */
#define SR_TMID_THREAD                1
#define SR_TMID_SEMAPHORE             2
#define SR_TMID_EVENT_FLAG            3
#define SR_TMID_MBOX                  4
#define SR_TMID_VPL                   5
#define SR_TMID_FPL                   6
#define SR_TMID_MPIPE                 7
#define SR_TMID_CALLBACK              8
#define SR_TMID_THREAD_EVENT_HANDLER  9
#define SR_TMID_ALARM                 10
#define SR_TMID_VTIMER                11
#define SR_TMID_SLEEP_THREAD          64
#define SR_TMID_DELAY_THREAD          65
#define SR_TMID_SUSPEND_THREAD        66
#define SR_TMID_DORMANT_THREAD        67
typedef void (*SrUidVisitor)(uint32_t uid, void *ctx);
/* Calls visit(uid, ctx), in table order, for every live object of list class `tmid` that
 * the scheduler owns: threads, the four thread-state lists and alarms. The state lists use
 * the same status and wait type sceKernelReferThreadStatus reports. Returns 1 when `tmid` is
 * one of those classes, 0 otherwise (nothing visited). */
int      sched_visit_threadman_ids(int tmid, SrUidVisitor visit, void *ctx);
uint32_t sched_thread_exit_status(uint32_t uid);
uint32_t sched_thread_stack_free_size(uint32_t uid);  /* sceKernelGetThreadStackFreeSize */
int      sched_extend_stack(uint32_t size, uint32_t *sp_out);  /* 1; 0 no memory; -1 too deep */
void     sched_end_stack_extension(void);
/* The calling thread's user-visible stack range (sceKernelCheckThreadStack); 0 with no thread. */
int      sched_current_thread_stack_range(uint32_t *base_out, uint32_t *size_out);
/* High user-partition blocks, carved from the top of the thread-stack arena (sched.c). At most
 * SR_SCHED_ARENA_HIGH_BLOCK_MAX are live at once (hle_internal.h HLE_MAX_PARTITION_BLOCKS); the
 * arena's free-range table is sized from it. */
#define SR_SCHED_ARENA_HIGH_BLOCK_MAX 4096
int      sched_partition_alloc_high(uint32_t size, uint32_t ceiling, uint32_t *base_out);
/* The same, the block's low address rounded down to `align` (a power of two; 1 for none). */
int      sched_partition_alloc_high_aligned(uint32_t size, uint32_t align, uint32_t ceiling,
                                            uint32_t *base_out);
void     sched_partition_release_high(uint32_t base, uint32_t size);
/* Whether an address inside the thread-stack arena is free there; *end_out bounds the answer. */
int      sched_stack_arena_free_at(uint32_t addr, uint32_t *end_out);
/* hle.c: told after a thread stack or High block's owner gives it back to the arena (base, size). */
typedef void (*SrSchedArenaRelease)(uint32_t base, uint32_t size);
void     sched_set_arena_release_hook(SrSchedArenaRelease release);
/* Called after each delivered VBLANK's sr_vblank_tick, while guest execution is paused on it.
 * NULL: nothing is called. */
void     sched_set_vblank_host(void (*host)(void));
void     sched_set_current_join_target(uint32_t uid);
void     sched_clear_current_join_target(void);
int      sched_take_current_join_result(uint32_t uid, uint32_t *result_out);
int      sched_current_priority(void);
int      sched_is_dormant(uint32_t uid);
uint32_t sched_current_uid(void);                   /* 0 when no thread is current */
/* The scheduler's half of describing thread `uid` (#2172): SR_RESUME_OK and its switched-out
 * call records, or the refusal and why. A thread is refused while it is running (the current
 * one, including while its own sr_yield services an interrupt), when it was switched out
 * inside a call and not by sr_yield's own switch, and when it is inside an import. */
SrResumeStatus sched_resume_switched_out(uint32_t uid, const SrAotReturnBoundaryStack **stack_out,
                                         const char **why_out);
/* The resume frames of thread `uid`, from the scheduler's side: the check above, then
 * sr_resume_describe on the thread's call records. */
static inline SrResumeStatus sched_resume_describe(uint32_t uid, SrResumeFrame *frames,
                                                   uint32_t capacity, uint32_t *count,
                                                   char *detail, size_t detail_cap) {
    const SrAotReturnBoundaryStack *stack = NULL;
    const char *why = "";
    const SrResumeStatus status = sched_resume_switched_out(uid, &stack, &why);
    if (status != SR_RESUME_OK) {
        if (count != NULL) *count = 0u;
        if (detail != NULL && detail_cap != 0u)
            snprintf(detail, detail_cap, "thread 0x%" PRIx32 " %s", uid, why);
        return status;
    }
    return sr_resume_describe(stack, s_cpu, frames, capacity, count, detail, detail_cap);
}
/* Keeps a host copy of the program's start arguments until sched_run has made its first thread, and
 * then passes them to it in place of r4 and r5. 0 when there is nothing to keep or no host memory. */
int      sched_set_root_arguments(const void *bytes, uint32_t size);
/* Run from the entry thread. 0 when the scheduler loop ends; SCHED_RUN_NO_ENTRY_THREAD when the
 * entry (module_start) thread could not be created and no guest thread ran;
 * SCHED_RUN_GUEST_DEADLOCK when it ended because a guest thread waits and nothing the runtime
 * runs can wake one (GUEST_DEADLOCK, #3382), which the driver ends with a failure status. */
#define SCHED_RUN_NO_ENTRY_THREAD 1
#define SCHED_RUN_GUEST_DEADLOCK  2
int      sched_run(uint32_t entry, uint32_t arglen, uint32_t argp);

/* PSP callback ABI: SceKernelCallbackFunction(int count, int arg, void *common).
 * PPSSPP (__KernelRunCallbackOnThread) passes { notifyCount, notifyArg, commonArgument },
 * so $a0 = notify count, $a1 = notify argument, $a2 = the arg registered at
 * sceKernelCreateCallback time.  Shared by the production dispatcher (hle.c) and the
 * scheduler selftest so the register order is asserted against the code the game runs. */
static inline void sr_callback_pack_args(CpuState *cpu, int notify_count,
                                         uint32_t notify_arg, uint32_t common_arg) {
    cpu->r[4] = (uint32_t)notify_count;
    cpu->r[5] = notify_arg;
    cpu->r[6] = common_arg;
}

/* Run one already-armed callback as a nested call on the owning thread's live register
 * file, the same way any other guest `jal` is dispatched: only the registers a real `jal`
 * sets (argument registers, $ra, $pc) are touched, and the full pre-call snapshot is
 * restored once the callback returns. Everything else -- callee-saved regs, HI/LO,
 * FPU/VFPU state, the guest stack -- is left exactly as the interrupted thread had it,
 * and is the callback's own prologue/epilogue's responsibility to save/restore per the
 * MIPS calling convention, matching real hardware/PPSSPP callback dispatch.
 *
 * dispatch_fn is injected (rather than calling dispatch_from_host() directly) so this exact
 * production code path can be unit-tested with a stand-in dispatcher instead of linking
 * the full recompiled runtime; hle.c passes the real dispatch_from_host().
 *
 * A callback function of 0 is a null code pointer the guest registered (#1375): the PSP
 * faults fetching it, so the run stops by name before any register is touched, and a
 * zero-based image's offset-0 function never runs in its place.
 *
 * Returns the callback's $v0 (observed before the interrupted context is restored), so
 * the caller can implement the PSP kernel's "a callback that returns non-zero is
 * automatically deleted" rule. */
static inline uint32_t sr_callback_dispatch_one(CpuState *cpu, uint32_t entry, int notify_count,
                                                uint32_t notify_arg, uint32_t common_arg,
                                                void (*dispatch_fn)(CpuState *, uint32_t)) {
    if (entry == 0u) sr_null_code_entry(cpu, "callback");
    CpuState save = *cpu;
    SrAotReturnBoundaryScope boundary_scope;
    sr_aot_return_boundary_scope_begin(&boundary_scope, save.r[29], save.r[29]);
    sr_callback_pack_args(cpu, notify_count, notify_arg, common_arg);
    /* PSP callbacks are nested calls on the interrupted thread. In particular, $gp
     * is inherited from that live context; the kernel does not install a
     * callback-global GP. */
    cpu->r[31] = SR_HOST_RETURN_PC;
    cpu->pc = entry;
    dispatch_fn(cpu, entry);
    uint32_t ret = cpu->r[2];
    int boundary_scope_failed = sr_aot_return_boundary_scope_end(
        cpu, &boundary_scope, "PSP callback");
    uint32_t callback_flow_kind = cpu->flow_kind;
    uint32_t callback_flow_target = cpu->flow_target;
    *cpu = save;
    if (boundary_scope_failed || callback_flow_kind == SR_FLOW_FATAL) {
        cpu->flow_kind = SR_FLOW_FATAL;
        cpu->flow_target = callback_flow_target;
    }
    /* The interrupted thread resumes as after an exception return: its ll..sc
     * window, if any, is over (MIPS32 LLbit is cleared by eret). */
    sr_cpu_link_clear(cpu);
    return ret;
}

void sr_unimplemented(uint32_t pc, const char *reason);

#include <setjmp.h>
/* The runtime arms its non-local exits (g_hle_jmp, a guest thread's unwind point, the sweep and
 * snapshot stops) with sr_setjmp, never with setjmp (#3320). Those jumps cross only this
 * project's C frames, which hold nothing to unwind, so longjmp has only to restore the saved
 * registers. On x86-64 MinGW, setjmp() passes __builtin_frame_address(0) as the frame for
 * longjmp() to unwind to with the Windows unwinder, and taking that address makes GCC set the
 * caller's frame pointer at the top of its frame while it still records its XMM saves from the
 * stack pointer. The unwinder applies those offsets to the frame pointer and reads above the
 * frame: off the stack when the frame is near the top, an access violation instead of the stop.
 * A null frame is MinGW's own non-SEH setjmp (__USE_MINGW_SETJMP_NON_SEH): no unwinding, as on
 * every other host. */
#if defined(__MINGW32__) && defined(__x86_64__)
#define sr_setjmp(buffer) _setjmp((buffer), NULL)
#else
#define sr_setjmp(buffer) setjmp(buffer)
#endif
extern jmp_buf g_hle_jmp;

/* ---- register conflict resolution ---- */
#undef r0
#undef r1
#undef r2
#undef r3
#undef r4
#undef r5
#undef r6
#undef r7
#undef r8
#undef r9
#undef r10
#undef r11
#undef r12
#undef r13
#undef r14
#undef r15
#undef r16
#undef r17
#undef r18
#undef r19
#undef r20
#undef r21
#undef r22
#undef r23
#undef r24
#undef r25
#undef r26
#undef r27
#undef r28
#undef r29
#undef r30
#undef r31


#ifdef __cplusplus
#include "cpu.h"
static_assert(SR_CPUSTATE_ABI_VERSION == 3u, "unsupported CpuState ABI version");
static_assert(sizeof(::CpuState) == sizeof(ref::CpuState), "CpuState structural layout drift detected!");
#define SR_CPUSTATE_OFFSET_ASSERT(field) \
    static_assert(offsetof(::CpuState, field) == offsetof(ref::CpuState, field), \
                  "CpuState offset drift: " #field)
SR_CPUSTATE_OFFSET_ASSERT(r);
SR_CPUSTATE_OFFSET_ASSERT(hi);
SR_CPUSTATE_OFFSET_ASSERT(lo);
SR_CPUSTATE_OFFSET_ASSERT(pc);
SR_CPUSTATE_OFFSET_ASSERT(f);
SR_CPUSTATE_OFFSET_ASSERT(fi);
SR_CPUSTATE_OFFSET_ASSERT(fcr31);
SR_CPUSTATE_OFFSET_ASSERT(fpcond);
SR_CPUSTATE_OFFSET_ASSERT(v);
SR_CPUSTATE_OFFSET_ASSERT(vi);
SR_CPUSTATE_OFFSET_ASSERT(vfpuCtrl);
SR_CPUSTATE_OFFSET_ASSERT(cop0);
SR_CPUSTATE_OFFSET_ASSERT(next_pc);
SR_CPUSTATE_OFFSET_ASSERT(in_delay_slot);
SR_CPUSTATE_OFFSET_ASSERT(flow_kind);
SR_CPUSTATE_OFFSET_ASSERT(flow_target);
SR_CPUSTATE_OFFSET_ASSERT(llbit);
#undef SR_CPUSTATE_OFFSET_ASSERT
#endif

#endif
