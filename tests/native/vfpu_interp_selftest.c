// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// vfpu_interp_selftest.c — executable regression suite for issue #184.
//
// Drives the REAL sr_vfpu_interp (the production VFPU fallback decoder that
// codegen.py delegates lvl/lvr/svl/svr and misaligned lv.q/sv.q to) against a
// real guest arena. It proves, by executing the code rather than by reading
// its shape:
//
//   * quad loads/stores are all-or-nothing: a span that is not entirely
//     guest-readable/writable rejects the whole op, as SR_VFPU_ACCESS_REFUSED
//     and never as an unknown encoding (SR_VFPU_OTHER), BEFORE any destination
//     lane or guest word is committed (destination and guest state verified
//     unchanged), including exact-end, one-lane-short, first-byte-invalid and
//     wrapped-address cases;
//   * the left/right merge forms preflight their exact sub-span (which always
//     lies inside the aligned 16-byte window containing the address); the last
//     fully in-range window is accepted for each form, the first out-of-range
//     window is rejected with zero state change;
//   * rejected ops do not consume S/T/D prefix state (full CpuState memcmp);
//   * vcrs rejects non-triple widths before any source read (full-state
//     memcmp, mirroring the fuzzer's guard check) and computes the triple form;
//   * the vrot overlap quirk only inspects ACTIVE destination lanes — a scalar
//     source register 0 must not match a zero-filled inactive pair lane, while
//     an active source lane still triggers the cosine-recompute quirk;
//   * the shared VASIN helper matches the real-PSP measured domain words,
//     including signed invalid-NaN payloads just outside +/-1;
//   * vscmp.s/vsge.s/vslt.s return the 45 words a PSP-3000 measured
//     (PSP-VFPU-CMP-001), in the generated code and the interpreter alike, and
//     vscmp at every width follows the PSP-HLE-ISSUES-001 cells (denormals
//     flushed, NaNs ordered by bit pattern);
//   * vrndi.s steps the random unit by the PSP-HLE-ISSUES-001 rule in the
//     generated code and the interpreter alike, and the vrnd forms and prefixes
//     without a recorded rule fail closed;
//   * mtvc to the S/T/D prefixes and RCX0-7 stores the words a PSP reads back
//     (pspautotests prefix_ctrl and vrnd), in both lanes;
//   * vh2f.s/.p, vuc2i.s, vsocp.s/.p, vwbn.s and vrndf1.s/vrndf2.s return the
//     PSP-VFPU-FORMS-001 words in both lanes, and their unmeasured widths and
//     prefixes fail closed;
//   * vdet.p/.t/.q, vsbn.s, vt5551.q, vt5650.q and the vc2i/vuc2i words with
//     .q size bits return the pspautotests words recorded on a PSP, and their
//     unrecorded widths and prefixes fail closed;
//   * vocp, vcrs.t and vfim.s return the NaN, infinity, denormal and signed-zero
//     words of PSP-VFPU-WIDEROPS-001, PSP-VFPU-PREFIX-001 and the pspautotests
//     .expected files in both lanes;
//   * every census form the generated code emits directly agrees with the
//     interpreter at every register-overlap signature its encoding allows, on
//     seeded states with edge-value lanes and drawn S/T/D prefixes (the alias
//     and edge-value sweep, issue #326), and a seeded alias mutant is caught;
//   * valid aligned quad round-trips still work.
//
// The final check count is printed by the executable. No game inputs or private
// data required. Run via `make vfpu-interp-selftest` (also wired into
// tools/nk_manager.ps1 -Action Verify and the Linux native CI gate, where the
// ASan/UBSan build runs as the uninitialized-read/overflow gate).

#define _CRT_SECURE_NO_WARNINGS
/* White-box: include the real runtime + interpreter as translation units so the
 * selftest exercises the production sr_vfpu_interp, sr_vread/sr_vwrite, the
 * transcendental kernels and the guest-memory accessors directly (the same
 * pattern tests/native/heap_selftest.c uses for recomp.c). */
#include "recomp.c"
#include "vfpu_tables.c"
#include "vfpu_interp.c"
#include "vfpu_overlap_diff_cases.h"

/* No GE renderer is linked by this VFPU-only harness. */
volatile int g_sr_vram_read_pending;
void sr_ge_vram_read_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_commit(uint32_t addr, uint32_t width) { (void)addr; (void)width; }

#include <fenv.h>
#include <stdio.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, name)                                                      \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL: %s (line %d)\n", name, __LINE__);           \
        }                                                                      \
    } while (0)
#define CHECKB(badvar, cond, name)                                             \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            (badvar) = 1;                                                      \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL: %s (line %d)\n", name, __LINE__);           \
        }                                                                      \
    } while (0)

/* --- Stubs for runtime symbols recomp.c references (mirrors heap_selftest.c).
 * These back the scheduler/driver/HLE plumbing that the interp path never
 * invokes on the cases below; the tested path uses only the real code. */
uint32_t g_sr_debug = 0;
SrMemWatch g_sr_mem_watches[SR_MAX_MEM_WATCHES];
int g_sr_mem_watch_count_storage = 0;
atomic_uint_least32_t g_sr_store_armed;
int g_sr_metadata_watch = 0;
uint32_t g_sr_mem_watch_context_pc = 0;
unsigned g_sr_mem_watch_context_limit = 0;
unsigned g_sr_mem_watch_context_count = 0;
int g_sr_mem_watch_context_fpr = -1;
uint32_t g_sr_mem_watch_context_fpr_value = 0;
uint32_t g_sr_store_context_pc_storage = 0;
unsigned g_sr_store_context_count = 0;
unsigned g_sr_store_context_limit = 0;
int g_sr_store_context_mem_gpr = -1;
uint32_t g_sr_store_context_mem_offset = 0;
unsigned g_sr_store_context_mem_words = 0;
int g_sr_last_writer_enabled_storage = 0;
static struct { uint32_t address, width, value, pc; } memory_writes[16];
static unsigned memory_write_count;

void sr_note_mem_write(uint32_t addr, uint32_t width, uint32_t val, uint32_t pc) {
    if (g_sr_last_writer_enabled &&
        memory_write_count < sizeof memory_writes / sizeof memory_writes[0]) {
        memory_writes[memory_write_count].address = addr;
        memory_writes[memory_write_count].width = width;
        memory_writes[memory_write_count].value = val;
        memory_writes[memory_write_count].pc = pc;
        memory_write_count++;
    }
}
CpuState *s_cpu = NULL;
int sr_sched_on = 0;
atomic_int_least32_t sr_timeslice;
atomic_int_least32_t sr_preempt_due;

uint32_t sched_current_uid(void) { return 0u; }
void sched_exit_current(int32_t status) { (void)status; }
void sched_exit_current_delete(int32_t status) { (void)status; }
uint32_t sched_start_thread(uint32_t uid, uint32_t arglen, uint32_t argp) { (void)uid; (void)arglen; (void)argp; return 0; }
uint32_t sched_terminate_thread(uint32_t uid) { (void)uid; return 0; }
uint32_t sched_delete_thread(uint32_t uid) { (void)uid; return 0; }
uint32_t sched_thread_wakeup(uint32_t uid) { (void)uid; return 0; }
void sched_set_current_join_target(uint32_t uid) { (void)uid; }
void sched_clear_current_join_target(void) {}
int sched_take_current_join_result(uint32_t uid, uint32_t *result_out) { (void)uid; (void)result_out; return 0; }
uint32_t sr_get_ge_status(void) { return 0u; }
uint32_t sr_hle_resolve_late_import(uint32_t nid) { (void)nid; return 0u; }
uint32_t sr_syscall(CpuState *s, uint32_t nid) { (void)s; (void)nid; return 0u; }
void sr_yield(CpuState *s) { (void)s; }
uint64_t SDL_GetTicksNS(void) { return 0u; }

#define VFPU_OP(op) ((uint32_t)(op) << 26)

static uint32_t lvq(int rs, int vt, uint32_t imm) {
    return VFPU_OP(0x36) | ((uint32_t)rs << 21) | ((uint32_t)vt << 16) | (imm & 0xFFFCu);
}
static uint32_t svq(int rs, int vt, uint32_t imm) {
    return VFPU_OP(0x3e) | ((uint32_t)rs << 21) | ((uint32_t)vt << 16) | (imm & 0xFFFCu);
}
static uint32_t lvlq(int rs, int vt, uint32_t imm) {
    return VFPU_OP(0x35) | ((uint32_t)rs << 21) | ((uint32_t)vt << 16) | (imm & 0xFFFCu);
}
static uint32_t svlq(int rs, int vt, uint32_t imm) {
    return VFPU_OP(0x3d) | ((uint32_t)rs << 21) | ((uint32_t)vt << 16) | (imm & 0xFFFCu);
}

/* Arena end: the guest arena covers phys [0, 0x0c000000). */
#define ARENA_END 0x0c000000u

/* Fresh state with deliberately NON-identity prefixes so prefix consumption
 * (or the absence of it) is detectable on rejected ops. Compute-path tests
 * override vfpuCtrl[2] to 0 (identity D prefix) before asserting values. */
static void setup_state(CpuState *s) {
    memset(s, 0, sizeof(*s));
    s->vfpuCtrl[0] = 0x12345678u;
    s->vfpuCtrl[1] = 0x23456789u;
    s->vfpuCtrl[2] = 0x3456789au;
}

static void setup_identity_compute(CpuState *s) {
    memset(s, 0, sizeof(*s));
    s->vfpuCtrl[0] = 0xe4u;  /* identity S prefix */
    s->vfpuCtrl[1] = 0xe4u;  /* identity T prefix */
    s->vfpuCtrl[2] = 0u;     /* identity D prefix */
}

static void fill_vi(CpuState *s, uint32_t base) {
    for (int i = 0; i < 4; i++) s->vi[base + (uint32_t)i] = 0xA5A5A500u + (uint32_t)i;
}

static int vi_unchanged(const CpuState *s, uint32_t base, uint32_t value0) {
    for (int i = 0; i < 4; i++)
        if (s->vi[base + (uint32_t)i] != value0 + (uint32_t)i) return 0;
    return 1;
}

static uint32_t cop2_transfer(int sub, int rt, int imm) {
    return (0x12u << 26) | ((uint32_t)sub << 21) |
           ((uint32_t)rt << 16) | (uint32_t)imm;
}

static int check_cop2_control_transfers(void) {
    CpuState s;
    int bad = 0;

    /* 128..143 are the complete vfpuCtrl[0..15] register window. Exercise
     * both directions through the production interpreter, including the
     * upper twelve indices that previously fell through the guard. */
    for (int i = 0; i < 16; i++) {
        const uint32_t value = 0xA5000000u + (uint32_t)i;
        setup_state(&s);
        s.vfpuCtrl[i] = value;
        CHECK(sr_vfpu_interp(&s, cop2_transfer(3, 5, 128 + i)) == SR_VFPU_COMPUTE,
              "mfvc accepts every VFPU control register");
        CHECK(s.r[5] == value, "mfvc reads the selected VFPU control register");

        setup_state(&s);
        s.r[5] = value;
        CHECK(sr_vfpu_interp(&s, cop2_transfer(7, 5, 128 + i)) == SR_VFPU_COMPUTE,
              "mtvc accepts every VFPU control register");
        /* The bits each register keeps: check_vfpu_cc_write_mask (VFPU_CC) and
         * check_mtvc_control_write_masks (prefixes, RCX0-7) hold the recorded rows. */
        const uint32_t stored = i <= 1 ? (value & 0xfffffu) : i == 2 ? (value & 0xfffu)
                                : i == 3 ? (value & 0x3fu) : i < 8 ? value
                                : (value & 0xfffffu) | 0x3f800000u;
        CHECK(s.vfpuCtrl[i] == stored, "mtvc writes the selected VFPU control register");
    }

    setup_state(&s);
    const CpuState before = s;
    CHECK(sr_vfpu_interp(&s, cop2_transfer(3, 5, 144)) == SR_VFPU_OTHER,
          "mfvc rejects the first control register outside the window");
    CHECK(memcmp(&s, &before, sizeof(s)) == 0,
          "invalid mfvc leaves the complete CpuState unchanged");
    bad |= memcmp(&s, &before, sizeof(s)) != 0;
    return bad;
}

static int check_vfpu_cc_write_mask(void) {
    /* PSP-VFPU-CCCMOV-001 (PSP-3000, 2026-11-08, issue #326, probe case vfpu-cc-cmov, cells
     * cc-roundtrip-p0/p1): mtvc then mfvc on VFPU_CC (control register 3) read back
     * written & 0x3f in every cell. */
    static const uint32_t written[] = {0x00u, 0x3fu, 0x15u, 0x2au, 0x01u, 0x10u, 0x20u,
                                       0x40u, 0x80u, 0xffu, 0x100u, 0xffffffffu};
    CpuState s;
    int bad = 0;
    for (size_t i = 0; i < sizeof(written) / sizeof(written[0]); i++) {
        setup_state(&s);
        s.r[5] = written[i];
        CHECK(sr_vfpu_interp(&s, cop2_transfer(7, 5, 128 + 3)) == SR_VFPU_COMPUTE,
              "mtvc accepts VFPU_CC");
        s.r[6] = 0xa5a5a5a5u;
        CHECK(sr_vfpu_interp(&s, cop2_transfer(3, 6, 128 + 3)) == SR_VFPU_COMPUTE,
              "mfvc reads VFPU_CC");
        CHECK(s.r[6] == (written[i] & 0x3fu), "VFPU_CC reads back the written value and 0x3f");
        bad |= s.r[6] != (written[i] & 0x3fu);
    }
    return bad;
}

/* PSP-VFPU-QUADWB-001 (PSP-3000, 2026-11-08, issue #326, probe case vfpu-quad-wb, base $t2 =
 * r10, 16-byte aligned): bit 1 of an aligned lv.q/sv.q is the write-back flag. The console
 * showed the flag does not change the base register in any form (offsets 0, +16, +32, -16;
 * four stores in a row from one base did not drift) and that the access uses base + offset,
 * as the plain word does. This pins that read in the interpreter. */
static int check_quad_wb_measured(void) {
    CpuState s;
    int bad = 0;
    {
        static const uint32_t offsets[4] = {0x0000u, 0x0010u, 0x0020u, 0xFFF0u};
        const uint32_t base = 0x08004200u;
        for (int k = 0; k < 4; k++) {
            const uint32_t at = base + (uint32_t)(int32_t)(int16_t)offsets[k];
            sr_mem_init();
            setup_state(&s);
            s.r[10] = base;
            for (int i = 0; i < 4; i++) MEM_W32(at + (uint32_t)i * 4u, 0x5a5a0000u + (uint32_t)i);
            fill_vi(&s, 0);
            CHECK(sr_vfpu_interp(&s, lvq(10, 0, offsets[k]) | 2u) == SR_VFPU_COMPUTE,
                  "lv.q with the write-back bit set loads");
            CHECK(s.vi[0] == 0x5a5a0000u && s.vi[3] == 0x5a5a0003u && s.r[10] == base,
                  "lv.q wb loads from base + offset and leaves the base register unchanged");
            for (int i = 0; i < 4; i++) s.vi[i] = 0xc0de0000u + (uint32_t)i;
            CHECK(sr_vfpu_interp(&s, svq(10, 0, offsets[k]) | 2u) == SR_VFPU_STATE,
                  "sv.q with the write-back bit set stores");
            CHECK(MEM_R32(at) == 0xc0de0000u && MEM_R32(at + 12u) == 0xc0de0003u && s.r[10] == base,
                  "sv.q wb stores at base + offset and leaves the base register unchanged");
        }
        /* Four stores in a row from one base land in order and the base never drifts. */
        sr_mem_init();
        setup_state(&s);
        s.r[10] = base;
        for (int q = 0; q < 4; q++) {
            for (int i = 0; i < 4; i++) s.vi[i] = 0xc0de0000u + ((uint32_t)q << 8) + (uint32_t)i;
            CHECK(sr_vfpu_interp(&s, svq(10, 0, (uint32_t)q * 16u) | 2u) == SR_VFPU_STATE &&
                  s.r[10] == base, "a run of sv.q wb from one base does not drift the base");
        }
        CHECK(MEM_R32(base) == 0xc0de0000u && MEM_R32(base + 16u) == 0xc0de0100u &&
              MEM_R32(base + 32u) == 0xc0de0200u && MEM_R32(base + 60u) == 0xc0de0303u,
              "a run of sv.q wb stores each quad at its own offset");
    }
    return bad;
}

/* #326. PSP-VFPU-PREFIX-001 preserves pending prefixes across all three barriers.
 * vsgn and vt4444 follow HARDWARE_ORACLE (2026-10-24) and PSP-VFPU-VUS2I-001.
 * The reserved forms lack a general rule. A bad span tests refusal only. */
static int check_census_boundaries(void) {
    int bad = 0;
    for (unsigned i = 0; i < sizeof residual_words / sizeof residual_words[0]; i++) {
        const uint32_t w = residual_words[i], op = w >> 26;
        CpuState want;
        setup_identity_compute(&want);
        want.pc = GENERATED_VFPU_MEMORY_PC;
        for (int j = 0; j < 128; j++) want.vi[j] = 0xc0000000u;
        if (op == 0x3f) {
            want.vfpuCtrl[0] = 0x100e4u;
            want.vfpuCtrl[2] = 1u;
        }
        if (w == 0xd0598090u) {
            want.vi[0] = 0x12345678u;
            want.vi[1] = 0x9abcdef0u;
        }
        CpuState aot = want, interp = want;
        const int rc = sr_vfpu_interp(&interp, w);
        residual_run(&aot, w);
        int kind = SR_VFPU_OTHER;
        if (op == 0x32 || op == 0x36 || op == 0x3a || op == 0x3e) {
            kind = SR_VFPU_ACCESS_REFUSED;
        } else if (w == 0xffff0000u || w == 0xffff0320u || w == 0xffff040du) {
            kind = SR_VFPU_STATE;
        } else if (w == 0xd04a0000u || w == 0xd04a80ffu) {
            kind = SR_VFPU_COMPUTE;
            if (w == 0xd04a0000u) want.vi[0] = 0xbf800000u;
            else want.vi[123] = want.vi[127] = want.vi[115] = want.vi[119] = 0xbf800000u;
        } else if (w == 0xd0598090u) {
            kind = SR_VFPU_COMPUTE;
            want.vi[64] = 0x9bdf1357u;
            want.vi[65] = 0xc000c000u;
        }
        const int stop = kind == SR_VFPU_OTHER || kind == SR_VFPU_ACCESS_REFUSED;
        int ok = rc == kind && !memcmp(&interp, &want, sizeof want);
        want.r[7] = !stop;
        ok &= sweep_stopped == stop && !memcmp(&aot, &want, sizeof want);
        if (!ok) fprintf(stderr, "census word %08x: result %d, stop %d\n", w, rc, sweep_stopped);
        CHECKB(bad, ok, "census result and following instruction");
    }
    return bad;
}

/* Synthetic states from the rules of PSP-VFPU-PREFIX-004 (vfpu-prefix-rest). */
static int check_rest(CpuState before, uint32_t w, int lane, uint32_t want) {
    CpuState a = before, b = before;
    int bad = 0;
    int kind = sr_vfpu_interp(&a, w);
    residual_run(&b, w);
    a.r[7] = 1;
    a.pc = b.pc;
    int ok = kind == (lane < 0 ? SR_VFPU_STATE : SR_VFPU_COMPUTE) && !sweep_stopped &&
             (lane < 0 ? a.vfpuCtrl[3] : a.vi[lane]) == want && sr_vfpu_pfx_none(&a) &&
             !memcmp(&a, &b, sizeof a);
    if (!ok) fprintf(stderr, "prefix-rest %08x lane %d: %08x / %08x want %08x\n", w, lane,
                     lane < 0 ? a.vfpuCtrl[3] : a.vi[lane], lane < 0 ? b.vfpuCtrl[3] : b.vi[lane], want);
    CHECKB(bad, ok, "prefix-rest result, next instruction and prefix consumption");
    return bad;
}

static int check_prefix_rest(void) {
    static const struct { uint32_t w, sp; int lane; float want; } order[] = {
        {0xd010a380, 0xe4, 0, 2}, {0x6384a380, 0xe4, 0, 0.5f}, {0x63a38480, 0xe4, 0, 2},
        {0xf1808480, 0xe4, 0, 380}, {0xf1848080, 0xe4, 0, 100},
        {0xf0048080, 0xe4, 11, 44}, {0xf0008480, 0xe4, 14, 44},
        {0xf2008480, 0xe4, 3, 4}, {0xf2638480, 0xe4, 0, 8},
        {0xf200a080, 0x100e4, 3, -8}, {0xf2638480, 0xf00e4, 0, -8},
        {0xf380a080, 0x100e4, 3, -4}, {0xf380a000, 0x100e4, 2, -4},
    };
    static const uint32_t bits[][3] = { /* input, vsbz.s, vlgb.s */
        {0, 0, 0xff800000}, {0x80000001, 0x80000001, 0xff800000},
        {0xff800000, 0x3f800000, 0xff800000}, {0x7f800000, 0x3f800000, 0x7f800000},
        {0xffc01235, 0xffc01235, 0xffb50000}, {0xc1200000, 0x3fa00000, 0x40400000},
        {0x00800000, 0x3f800000, 0xc2fc0000},
    };
    int bad = 0;
    CpuState s;
    setup_identity_compute(&s);
    s.vfpuCtrl[3] = 0x15;
    s.vfpuCtrl[0] = 0xb1;
    for (int c = 0; c < 16; c++) bad |= check_rest(s, 0x6c040000u | c, -1, 0x15);
    s.vfpuCtrl[0] = s.vfpuCtrl[1] = 0; /* both broadcast x */
    bad |= check_rest(s, 0x6c040001, -1, 0x3f);
    s.vfpuCtrl[0] = s.vfpuCtrl[1] = 0xf0e4;
    bad |= check_rest(s, 0x6c040001, -1, 0x3f);
    s.vfpuCtrl[1] = 0xe4; /* only x supplied by T, preserve z */
    bad |= check_rest(s, 0x6c040001, -1, 0x35);
    s.vfpuCtrl[0] = s.vfpuCtrl[1] = 0x03; /* skip x, fill yzw from x */
    s.vfpuCtrl[3] = 0;
    bad |= check_rest(s, 0x6c040081, -1, 0x3e);
    bad |= check_rest(s, 0x6c048001, -1, 0x3e);
    setup_identity_compute(&s);
    for (unsigned i = 0; i < sizeof bits / sizeof bits[0]; i++) {
        s.vi[16] = bits[i][0];
        bad |= check_rest(s, 0xd0360400, 0, bits[i][1]);
        bad |= check_rest(s, 0xd0370400, 0, bits[i][2]);
    }
    s.v[0] = -2;
    bad |= check_rest(s, 0xd0360008, 32, 0x3f800000);
    bad |= check_rest(s, 0xd0370008, 32, 0x3f800000);
    s.vfpuCtrl[0] = 0x1002; /* constant 2 */
    bad |= check_rest(s, 0xd0360400, 0, 0x3f800000);
    bad |= check_rest(s, 0xd0370400, 0, 0x3f800000);
    s.vfpuCtrl[0] = 0xe5; /* y is past the width: +0, not vlgb.s of 0 */
    bad |= check_rest(s, 0xd0360400, 0, 0);
    bad |= check_rest(s, 0xd0370400, 0, 0);
    for (unsigned i = 0; i < sizeof order / sizeof order[0]; i++) {
        const uint32_t w = order[i].w;
        const int lane = order[i].lane;
        s.vfpuCtrl[0] = order[i].sp;
        for (int j = 0; j < 32; j++) s.v[j] = 2;
        if (w >> 16 == 0xf380) s.v[lane] = 4;
        bad |= check_rest(s, w, lane, sr_vfpu_bits(order[i].want));
        if (w == 0xf2008480) continue; /* S000 is written last, so a snapshot also gets it right. */
        CpuState mutant = s;
        residual_run(&mutant, w | 0x10u);
        CHECKB(bad, !sweep_stopped && mutant.r[7] && mutant.v[64 + lane] != order[i].want,
               "reading every operand before writing misses the alias");
    }
    return bad;
}

static int check_generated_vfpu_memory(void) {
    const uint32_t base = 0x08001000u;
    /* The scalar trace field cannot describe partial quads. The write observer
     * records each committed word, including the left store below its EA. */
    static const struct { unsigned instruction, offset; uint32_t value; } expected[] = {
        {2, 4, 0xc0c00016u},
        {4, 32, 0xdead0010u}, {4, 36, 0xdead0014u}, {4, 40, 0xdead0018u}, {4, 44, 0xdead001cu},
        {5, 52, 0xc0c00033u}, {5, 48, 0xc0c00032u},
        {6, 68, 0xc0c00030u}, {6, 72, 0xc0c00031u}, {6, 76, 0xc0c00032u},
    };
    int bad = 0;
    for (unsigned lane = 0; lane < 3; lane++) {
        CpuState s;
        setup_state(&s);
        s.r[4] = base;
        s.r[5] = base + 16u;
        for (unsigned i = 0; i < 128; i++) s.vi[i] = 0xc0c00000u | i;
        for (unsigned i = 0; i <= 84; i += 4) MEM_W32(base + i, 0xdead0000u | i);

        sr_cpu_lle_set_enabled(lane != 0);
        memory_write_count = 0;
        sr_set_last_writer_enabled(1);
        if (lane == 0) {
            generated_vfpu_memory_default(&s);
        } else if (lane == 1) {
            generated_vfpu_memory_lle(&s);
        } else {
            for (unsigned i = 0;
                 i < sizeof generated_vfpu_memory_words / sizeof generated_vfpu_memory_words[0]; i++) {
                const uint32_t word = generated_vfpu_memory_words[i];
                const unsigned kind = (word >> 26) >= 0x3au ? SR_VFPU_STATE : SR_VFPU_COMPUTE;
                s.pc = GENERATED_VFPU_MEMORY_PC + 4u * i;
                CHECKB(bad, (unsigned)sr_vfpu_interp(&s, word) == kind, "VFPU memory operation executes");
            }
        }
        sr_set_last_writer_enabled(0);
        sr_cpu_lle_set_enabled(0);

        const unsigned count = sizeof expected / sizeof expected[0];
        CHECKB(bad, memory_write_count == count, "VFPU includes only the actual store words");
        for (unsigned i = 0; i < count && i < memory_write_count; i++) {
            CHECKB(bad, memory_writes[i].pc == GENERATED_VFPU_MEMORY_PC + 4u * expected[i].instruction &&
                   memory_writes[i].address == base + expected[i].offset &&
                   memory_writes[i].width == 4u && memory_writes[i].value == expected[i].value,
                   "VFPU ordered write event");
        }
        for (unsigned offset = 0; offset <= 84; offset += 4) {
            uint32_t want = 0xdead0000u | offset;
            for (unsigned i = 0; i < count; i++)
                if (expected[i].offset == offset) want = expected[i].value;
            CHECKB(bad, MEM_R32(base + offset) == want, "VFPU memory word or untouched neighbor");
        }
        CHECKB(bad, s.vi[9] == 0xdead000cu, "lv.s split register and positive offset");
        CHECKB(bad, s.vi[13] == 0xdead000cu, "lv.s split register and negative offset");
        for (unsigned i = 0; i < 4; i++) {
            CHECKB(bad, s.vi[17u + 4u * i] == 0xdead0010u + 4u * i, "lv.q transposed displaced lane");
            CHECKB(bad, s.vi[32u + i] == (i < 3 ? 0xc0c00030u + i : 0xc0c00023u),
                   "lvr.q changes only the three active lanes");
        }
    }
    return bad;
}

static int check_generated_svq_alignment(void) {
    /* PSP-A3-13: even a word-aligned sv.q at +8 traps with AdES and no writes.
     * Both the alignment helper and the interpreter fallback are linked here. */
    const uint32_t base = 0x08001000u;
    const uint32_t vector = 0x80000180u;
    int bad = 0;
    sr_exec_span_reset();
    CHECKB(bad, sr_exec_span_register(vector, vector + 4u), "SV.Q exception vector is owned");
    sr_cpu_lle_set_enabled(1);
    for (unsigned skew = 0; skew <= 8u; skew += 8u) {
        CpuState s;
        setup_state(&s);
        s.r[5] = base + skew;
        for (unsigned i = 0; i < 6; i++) MEM_W32(base + 4u * i, 0xdead0000u + i);
        for (unsigned i = 0; i < 4; i++) s.vi[20u + i] = 0xface0000u + i;
        memory_write_count = 0;
        sr_set_last_writer_enabled(1);
        generated_vfpu_svq_guard(&s);
        sr_set_last_writer_enabled(0);
        if (skew) {
            CHECKB(bad, s.flow_kind == SR_FLOW_EXCEPTION && s.flow_target == vector &&
                   ((s.cop0[SR_CP0_CAUSE] >> 2) & 31u) == SR_EXC_ADES &&
                   s.cop0[SR_CP0_EPC] == GENERATED_VFPU_GUARD_PC &&
                   s.cop0[SR_CP0_BADVADDR] == base + skew && s.r[7] == 0u,
                   "generated misaligned sv.q traps before its successor");
            CHECKB(bad, memory_write_count == 0, "misaligned sv.q commits no writes");
        } else {
            CHECKB(bad, s.flow_kind == SR_FLOW_NONE && s.r[7] == 1u,
                   "generated aligned sv.q completes");
            CHECKB(bad, memory_write_count == 4, "aligned sv.q commits four words");
        }
        for (unsigned i = 0; i < 6; i++) {
            const uint32_t expected = (skew == 0u && i < 4 ? 0xface0000u : 0xdead0000u) + i;
            CHECKB(bad, MEM_R32(base + 4u * i) == expected, "sv.q span and neighbors");
        }
    }
    sr_cpu_lle_set_enabled(0);
    sr_exec_span_reset();
    return bad;
}

static int check_quad_memops(void) {
    CpuState s;
    int bad = 0;

    /* 1. Valid aligned lv.q/sv.q round-trip inside RAM. */
    sr_mem_init();
    setup_state(&s);
    s.r[4] = 0x08001000u;
    for (int i = 0; i < 4; i++)
        MEM_W32(0x08001000u + (uint32_t)i * 4u, 0x11111111u * (uint32_t)(i + 1));
    fill_vi(&s, 0);
    CHECK(sr_vfpu_interp(&s, lvq(4, 0, 0)) == SR_VFPU_COMPUTE,
          "lv.q returns COMPUTE for an in-range span");
    CHECK(s.vi[0] == 0x11111111u && s.vi[1] == 0x22222222u &&
          s.vi[2] == 0x33333333u && s.vi[3] == 0x44444444u,
          "lv.q loads all four lanes");

    setup_state(&s);
    s.r[4] = 0x08002000u;
    for (int i = 0; i < 4; i++) s.vi[i] = 0x0bad0000u + (uint32_t)i;
    CHECK(sr_vfpu_interp(&s, svq(4, 0, 0)) == SR_VFPU_STATE,
          "sv.q returns STATE for an in-range span");
    CHECK(MEM_R32(0x08002000u) == 0x0bad0000u && MEM_R32(0x08002004u) == 0x0bad0001u &&
          MEM_R32(0x08002008u) == 0x0bad0002u && MEM_R32(0x0800200cu) == 0x0bad0003u,
          "sv.q stores all four lanes");

    /* 2. Span exactly ending at the arena boundary is legal. */
    setup_state(&s);
    s.r[4] = ARENA_END - 16u;  /* [ARENA_END-16, ARENA_END) fits exactly */
    fill_vi(&s, 0);
    CHECK(sr_vfpu_interp(&s, lvq(4, 0, 0)) == SR_VFPU_COMPUTE,
          "lv.q span exactly ending at arena end is accepted");

    /* 3. Final lane invalid: [ARENA_END-12, ARENA_END+4) crosses by one word.
     * The pre-#184 code committed lanes 0-2 before faulting on lane 3. */
    {
        setup_state(&s);
        s.r[4] = ARENA_END - 12u;
        fill_vi(&s, 0);
        const CpuState before = s;
        CHECK(sr_vfpu_interp(&s, lvq(4, 0, 0)) == SR_VFPU_ACCESS_REFUSED,
              "lv.q straddling the arena end is rejected");
        CHECK(vi_unchanged(&s, 0, 0xA5A5A500u),
              "lv.q rejection leaves every destination lane unchanged");
        CHECK(memcmp(&s, &before, sizeof(s)) == 0,
              "lv.q rejection leaves the whole CpuState (incl. prefixes) unchanged");
        bad |= !vi_unchanged(&s, 0, 0xA5A5A500u);
    }

    /* 4. One-lane-short: [ARENA_END-8, ARENA_END+8) — half the span valid. */
    setup_state(&s);
    s.r[4] = ARENA_END - 8u;
    fill_vi(&s, 0);
    CHECK(sr_vfpu_interp(&s, lvq(4, 0, 0)) == SR_VFPU_ACCESS_REFUSED,
          "lv.q with only half the span in range is rejected");
    CHECK(vi_unchanged(&s, 0, 0xA5A5A500u), "half-in-range lv.q leaves destination unchanged");

    /* 5. First byte invalid: base exactly at the arena end. */
    setup_state(&s);
    s.r[4] = ARENA_END;
    fill_vi(&s, 0);
    CHECK(sr_vfpu_interp(&s, lvq(4, 0, 0)) == SR_VFPU_ACCESS_REFUSED,
          "lv.q starting at the arena end is rejected");

    /* 6. Wrapped 32-bit address: base near UINT32_MAX with a negative offset
     * lands at 0xFFFF7FFF (phys 0x1FFF7FFF, outside the arena). */
    setup_state(&s);
    s.r[4] = 0xFFFFFFFFu;
    fill_vi(&s, 0);
    CHECK(sr_vfpu_interp(&s, lvq(4, 0, 0x8000u)) == SR_VFPU_ACCESS_REFUSED,
          "lv.q with a wrapped OOR address is rejected");
    CHECK(vi_unchanged(&s, 0, 0xA5A5A500u), "wrapped lv.q leaves destination unchanged");

    /* 6b. Alias boundary: SR_PHYS(a) = a & 0x1FFFFFFF, so 0x2Bxxxxxx aliases
     * to phys 0x0Bxxxxxx (the same guest RAM). A window exactly ending at the
     * arena end through the alias is legal (same accepted set as scalar
     * accessors); one byte further aliases past phys 0x0C000000 and must
     * reject all-or-nothing. */
    setup_state(&s);
    s.r[4] = 0x2BFFFFF0u;  /* aliases to 0x0BFFFFF0, window [.., 0x0C000000) */
    fill_vi(&s, 0);
    for (int i = 0; i < 4; i++) MEM_W32(0x0BFFFFF0u + (uint32_t)i * 4u, 0x51515151u + (uint32_t)i);
    CHECK(sr_vfpu_interp(&s, lvq(4, 0, 0)) == SR_VFPU_COMPUTE &&
          s.vi[0] == 0x51515151u && s.vi[3] == 0x51515154u,
          "lv.q through the phys alias at the arena end is accepted");
    setup_state(&s);
    s.r[4] = 0x2BFFFFF4u;  /* window [0x0BFFFFF4, 0x0C000004): crosses the end */
    fill_vi(&s, 0);
    CHECK(sr_vfpu_interp(&s, lvq(4, 0, 0)) == SR_VFPU_ACCESS_REFUSED && vi_unchanged(&s, 0, 0xA5A5A500u),
          "lv.q through the phys alias crossing the arena end is rejected");

    /* 7. sv.q rejection must not mutate ANY guest word (pre-#184 wrote the
     * first three words then faulted on the fourth). */
    setup_state(&s);
    s.r[4] = ARENA_END - 12u;  /* crossing span */
    for (int i = 0; i < 4; i++) s.vi[i] = 0x0bad0000u + (uint32_t)i;
    for (int i = 0; i < 4; i++) MEM_W32(ARENA_END - 12u + (uint32_t)i * 4u, 0xCAFE0000u + (uint32_t)i);
    CHECK(sr_vfpu_interp(&s, svq(4, 0, 0)) == SR_VFPU_ACCESS_REFUSED,
          "sv.q straddling the arena end is rejected");
    CHECK(MEM_R32(ARENA_END - 12u) == 0xCAFE0000u && MEM_R32(ARENA_END - 8u) == 0xCAFE0001u &&
          MEM_R32(ARENA_END - 4u) == 0xCAFE0002u,
          "sv.q rejection leaves every earlier guest word unchanged");

    /* 8. Left/right merge forms preflight their exact sub-span. The sub-span
     * always lies inside the aligned 16-byte window containing addr (the left
     * form starts at the window base, the right form ends at the window top),
     * and the arena end is itself 16-byte aligned, so a window is either fully
     * in range or fully out: there is no partially-OOR window at this boundary.
     * The tests therefore pin the exact boundary semantics: the last fully
     * in-range window (and each of its sub-forms) is accepted, the first
     * out-of-range window is rejected with zero state change. */
    setup_state(&s);
    s.r[4] = ARENA_END - 4u;  /* window [ARENA_END-16, ARENA_END): fully in range */
    fill_vi(&s, 0);
    MEM_W32(ARENA_END - 4u, 0x77777777u);
    CHECK(sr_vfpu_interp(&s, lvlq(4, 0, 0)) == SR_VFPU_COMPUTE && s.vi[3] == 0x77777777u,
          "lvl.q with a single in-range word is accepted");
    /* lvr.q (right variant, bit 1 of the low 16 selects it): word offset 3 ->
     * sub-span [ARENA_END-4, ARENA_END), one word, also fully in range. */
    setup_state(&s);
    s.r[4] = ARENA_END - 4u;
    fill_vi(&s, 0);
    CHECK(sr_vfpu_interp(&s, lvlq(4, 0, 0) | 2u) == SR_VFPU_COMPUTE && s.vi[0] == 0x77777777u,
          "lvr.q with a single in-range word is accepted");
    /* svl.q (left store) over the full window stores all four words. */
    setup_state(&s);
    s.r[4] = ARENA_END - 4u;
    for (int i = 0; i < 4; i++) s.vi[i] = 0x0bad0000u + (uint32_t)i;
    /* svl.q at word offset 3 stores vi[3] at addr and vi[0] at addr-12. */
    CHECK(sr_vfpu_interp(&s, svlq(4, 0, 0)) == SR_VFPU_STATE &&
          MEM_R32(ARENA_END - 16u) == 0x0bad0000u && MEM_R32(ARENA_END - 4u) == 0x0bad0003u,
          "svl.q stores the full in-range window");
    /* First out-of-range window: base exactly at the arena end rejects the
     * left/right forms too, with no destination or prefix change. */
    {
        setup_state(&s);
        s.r[4] = ARENA_END;
        fill_vi(&s, 0);
        const CpuState before = s;
        CHECK(sr_vfpu_interp(&s, lvlq(4, 0, 0) | 2u) == SR_VFPU_ACCESS_REFUSED && vi_unchanged(&s, 0, 0xA5A5A500u),
              "lvr.q at the first OOR window is rejected without destination change");
        CHECKB(bad, memcmp(&s, &before, sizeof(s)) == 0,
               "lvr.q rejection leaves the whole CpuState (incl. prefixes) unchanged");
    }
    /* svl.q at the first OOR window leaves guest memory unchanged. */
    setup_state(&s);
    s.r[4] = ARENA_END;
    for (int i = 0; i < 4; i++) s.vi[i] = 0x0bad0000u + (uint32_t)i;
    CHECK(sr_vfpu_interp(&s, svlq(4, 0, 0)) == SR_VFPU_ACCESS_REFUSED,
          "svl.q at the first OOR window is rejected");

    return bad;
}

static int check_vcrs_widths(void) {
    CpuState s;
    int bad = 0;
    const uint32_t base = (0x19u << 26) | (5u << 23) | (1u << 16) | (2u << 8) | 3u;
    /* vs=2, vt=1, vd=3; vsize(w)=(((w>>7)&1)|((w>>14)&2))+1, so the width
     * encodings are .s=none, .p=bit7, .t=bit15, .q=bits15|7. All reserved
     * widths (1, 2, 4 lanes) must be rejected; only .t (3 lanes) is legal. */
    const uint32_t widths[] = {0u, 1u << 7, (1u << 15) | (1u << 7)};
    for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
        setup_state(&s);
        const CpuState before = s;
        int rc = sr_vfpu_interp(&s, base | widths[i]);
        if (rc != SR_VFPU_OTHER || memcmp(&s, &before, sizeof(s)) != 0) bad = 1;
    }
    CHECK(!bad, "vcrs rejects .s/.p/.q widths with zero state change (no prefix consumption)");

    /* Legal triple form: physical lanes for vs=2 (n=3) are {8,9,10}, vt=1 are
     * {4,5,6}, vd=3 are {12,13,14}. ss={1,2,0,3}, ts={2,0,1,3}:
     * d[0]=a[1]*b[2], d[1]=a[2]*b[0], d[2]=a[0]*b[1]. */
    setup_identity_compute(&s);
    s.v[8] = 2.0f; s.v[9] = 3.0f; s.v[10] = 5.0f;   /* a = {2,3,5} */
    s.v[4] = 7.0f; s.v[5] = 11.0f; s.v[6] = 13.0f;  /* b = {7,11,13} */
    s.vi[12] = 0; s.vi[13] = 0; s.vi[14] = 0;
    int rc = sr_vfpu_interp(&s, base | (2u << 14));  /* .t width (bit 15) */
    CHECK(rc == SR_VFPU_COMPUTE, "vcrs.t is a compute op");
    CHECK(s.v[12] == 3.0f * 13.0f && s.v[13] == 5.0f * 7.0f && s.v[14] == 2.0f * 11.0f,
          "vcrs.t lane permutation matches the triple-vector contract");
    return bad;
}

static int check_vrot_overlap(void) {
    CpuState s;
    int bad = 0;
    /* vrot word: op 0x3c, sub 7 (bits 25:23), idx 29 (bits 25:21). */
    const uint32_t vrot = (0x3cu << 26) | (7u << 23) | (29u << 21);

    /* Inactive-lane regression: vrot.p, vs=0 (scalar angle at physical v[0]),
     * vd=1 (dest physical lanes {4,5}; register numbers {1,33}). The overlap
     * scan's zero-filled inactive dn entries are register 0, so scanning all
     * four would falsely match vs==0 and recompute the cosine from an inactive
     * zero lane. The fixed scan only inspects the n active lanes.
     * imm=1: sl=0 (sine lane), cl=1 (cosine lane). */
    setup_identity_compute(&s);
    s.v[0] = 0.5f;
    s.vi[4] = 0xDEAD0000u;
    s.vi[5] = 0xDEAD0001u;
    uint32_t w = vrot | (1u << 7) | (1u << 16) | (0u << 8) | 1u;  /* .p width */
    CHECK(sr_vfpu_interp(&s, w) == SR_VFPU_COMPUTE, "vrot.p computes");
    /* vd=1 with n=2 -> physical dest lanes {4,5}; d[0]=sine, d[1]=cosine. */
    CHECK(s.v[4] == sr_vfpu_sin(0.5f) && s.v[5] == sr_vfpu_cos(0.5f),
          "vrot.p does not recompute cosine from an inactive zero lane");
    if (s.v[5] != sr_vfpu_cos(0.5f)) bad = 1;

    /* Positive control: vs=1 (register 1 = physical v[4], an ACTIVE dest
     * lane). The cosine is recomputed from the written sine lane, giving
     * cos(sin(angle)) — the PPSSPP overlap quirk. */
    setup_identity_compute(&s);
    s.v[4] = 0.5f;  /* angle lives in an ACTIVE dest lane (v[4] == vd lane 0) */
    w = vrot | (1u << 7) | (1u << 16) | (1u << 8) | 1u;  /* .p width */
    CHECK(sr_vfpu_interp(&s, w) == SR_VFPU_COMPUTE &&
          s.v[5] == sr_vfpu_cos(sr_vfpu_sin(0.5f)) && s.v[4] == sr_vfpu_sin(0.5f),
          "vrot.p recomputes cosine from the written sine lane when vs is an active dest lane");

    /* .s, which no assembler writes: a single register's number has no transpose bit, so S001 (0x20) does
     * not hold an angle in S000, and S011 (0x21) holds its own. Read as a pair's, 0x20 is the row that
     * starts at S000 and 0x21 the one that starts at S001. Under an S prefix that names a constant (0x11e6,
     * 1/4) the sine takes the constant and the cosine the register's own angle, so only a cosine that reads
     * the sine back has 1/4 in it. Generated code leaves a prefix to this interpreter, so no comparison
     * shows it. A negation could not tell here: the cosine drops the sign. */
    static const struct { uint8_t vd, vs, reads_back; uint32_t pfxs; float sine_of; } single[] = {
        {0x20u, 0x00u, 0u, 0xe4u, 0.5f}, {0x21u, 0x21u, 1u, 0xe4u, 0.5f},
        {0x20u, 0x00u, 0u, 0x11e6u, 0.25f}, {0x21u, 0x21u, 1u, 0x11e6u, 0.25f}};
    for (unsigned i = 0; i < sizeof single / sizeof single[0]; i++) {
        uint8_t di[4], ai[4];
        vreg_idx(single[i].vd, 1, di);
        vreg_idx(single[i].vs, 1, ai);
        setup_identity_compute(&s);
        s.v[ai[0]] = 0.5f;
        s.vfpuCtrl[0] = single[i].pfxs;
        w = vrot | ((uint32_t)single[i].vs << 8) | single[i].vd;
        CHECKB(bad, sr_vfpu_interp(&s, w) == SR_VFPU_COMPUTE &&
                        s.v[di[0]] == sr_vfpu_cos(single[i].reads_back ? sr_vfpu_sin(single[i].sine_of) : 0.5f) &&
                        s.vfpuCtrl[0] == 0xe4u,
               "vrot.s reads the angle back only from its own destination register, and uses up its S prefix");
    }

    /* The cosine lane drops its D-prefix saturation, bits 2*cl..2*cl+1 (lane i's field, as
     * sr_vwrite reads it), not bits cl..cl+1; every other lane keeps its own. vrot.q,
     * vd=0 (matrix 0), vs=4 (matrix 1, no overlap), sine lane 0, cosine lane cl. */
    {
        uint8_t di[4], ai[1];
        vreg_idx(0, 4, di);
        vreg_idx(4, 1, ai);
        CHECKB(bad, sr_vfpu_cos(1.5f) < 0.0f && sr_vfpu_sin(1.5f) > 0.0f,
               "vrot prefix case: cos(1.5) is negative and sin(1.5) positive");
        for (unsigned cl = 1; cl <= 3; cl++) {
            /* Every lane sat 3 ([-1, 1]) and a negated sine: lane 0 keeps the negative sine.
             * A mask at bits cl..cl+1 turned lane 0's sat 3 into sat 1 ([0, 1]) at cl = 1. */
            setup_identity_compute(&s);
            s.v[ai[0]] = 0.5f;
            s.vfpuCtrl[2] = 0xFFu;
            w = vrot | (1u << 15) | (1u << 7) | ((0x10u | cl) << 16) | (4u << 8) | 0u;
            CHECKB(bad, sr_vfpu_interp(&s, w) == SR_VFPU_COMPUTE &&
                            s.v[di[0]] == -sr_vfpu_sin(0.5f) && s.v[di[cl]] == sr_vfpu_cos(0.5f),
                   "vrot.q under a sat-3 D prefix keeps the negative sine lane");
            /* Every lane sat 1 ([0, 1]) and a negative cosine: the cosine lane is not
             * saturated. A mask at bits cl..cl+1 left the cosine lane's field set at cl = 2, 3. */
            setup_identity_compute(&s);
            s.v[ai[0]] = 1.5f;
            s.vfpuCtrl[2] = 0x55u;
            w = vrot | (1u << 15) | (1u << 7) | (cl << 16) | (4u << 8) | 0u;
            CHECKB(bad, sr_vfpu_interp(&s, w) == SR_VFPU_COMPUTE &&
                            s.v[di[cl]] == sr_vfpu_cos(1.5f) && s.v[di[0]] == sr_vfpu_sin(1.5f) &&
                            s.vfpuCtrl[2] == 0u,
                   "vrot.q leaves the cosine lane unsaturated under a sat-1 D prefix");
        }
    }
    return bad;
}

static int check_vhdp_vmscl_overlap(void) {
    CpuState s;
    int bad = 0;

    /* vhdp.t (op 0x19 sub 4): destination overlaps source lanes.
     * vd=0x20 (physical v[1] for scalar result), vs=0x20 (v[0],v[4],v[8]), vt=0x00 (v[0],v[1],v[2]).
     * The scalar term is 1.0 * t[2] = v[2]. */
    setup_identity_compute(&s);
    s.v[0] = 2.0f;
    s.v[4] = 3.0f;
    s.v[8] = 5.0f;
    s.v[1] = 7.0f;
    s.v[2] = 11.0f;
    uint32_t vhdp = (0x19u << 26) | (4u << 23) | (0u << 16) | (0x20u << 8) | (1u << 15) | 0x20u;
    CHECK(sr_vfpu_interp(&s, vhdp) == SR_VFPU_COMPUTE, "vhdp.t overlap computes");
    CHECK(s.v[1] == 2.0f * 2.0f + 3.0f * 7.0f + 1.0f * 11.0f,
          "vhdp.t overlap accumulation matches dot-product contract");
    if (s.v[1] != 2.0f * 2.0f + 3.0f * 7.0f + 1.0f * 11.0f) bad = 1;

    /* vmscl.t (op 0x3C sub 4): scalar inside destination matrix.
     * vd=0x20 (v[0..10]), vs=0x20 (v[0..10]), vt=0x00 (scalar at v[0]).
     * PSP-VFPU-PREFIX-004: column 0 writes the scalar last. */
    setup_identity_compute(&s);
    s.v[0] = 3.0f;  /* scalar */
    s.v[1] = 2.0f;  /* source row 0 col 1 */
    s.v[4] = 5.0f;  /* source row 1 col 0 */
    s.v[9] = 7.0f;  /* source row 2 col 1 */
    uint32_t vmscl = (0x3Cu << 26) | (4u << 23) | (0u << 16) | (0x20u << 8) | (1u << 15) | 0x20u;
    CHECK(sr_vfpu_interp(&s, vmscl) == SR_VFPU_COMPUTE, "vmscl.t scalar-in-dest computes");
    CHECK(s.v[0] == 3.0f * 3.0f, "vmscl.t row0col0 uses original scalar");
    CHECK(s.v[1] == 2.0f * 3.0f, "vmscl.t row0col1 uses original scalar");
    CHECK(s.v[4] == 5.0f * 3.0f, "vmscl.t row1col0 uses original scalar");
    CHECK(s.v[9] == 7.0f * 3.0f, "vmscl.t row2col1 uses original scalar");
    if (s.v[0] != 3.0f * 3.0f || s.v[1] != 2.0f * 3.0f ||
        s.v[4] != 5.0f * 3.0f || s.v[9] != 7.0f * 3.0f) bad = 1;

    /* vmscl alias (Matrix1 which=1): scalar at register which (v[4] for which=1).
     * vs=0x20, vd=0x20. Column 0 again writes the scalar last. */
    setup_identity_compute(&s);
    s.v[0] = 4.0f;  /* source row 0 col 0 */
    s.v[1] = 3.0f;  /* source row 0 col 1 */
    s.v[4] = 6.0f;  /* scalar AND source row 1 col 0 */
    s.v[9] = 8.0f;  /* source row 2 col 1 */
    uint32_t vmscl_alias = (0x3Cu << 26) | (7u << 23) | (1u << 16) | (0x20u << 8) | (1u << 15) | 0x20u;
    CHECK(sr_vfpu_interp(&s, vmscl_alias) == SR_VFPU_COMPUTE, "vmscl alias scalar-in-dest computes");
    CHECK(s.v[0] == 4.0f * 6.0f, "vmscl alias row0col0 uses original scalar");
    CHECK(s.v[1] == 3.0f * 6.0f, "vmscl alias row0col1 uses original scalar");
    CHECK(s.v[4] == 6.0f * 6.0f, "vmscl alias row1col0 overwrites scalar");
    CHECK(s.v[9] == 8.0f * 6.0f, "vmscl alias row2col1 uses original scalar");
    if (s.v[0] != 4.0f * 6.0f || s.v[1] != 3.0f * 6.0f ||
        s.v[4] != 6.0f * 6.0f || s.v[9] != 8.0f * 6.0f) bad = 1;

    return bad;
}

static int check_overlap_diff(void) {
    CpuState s0, s1, s2;
    int bad = 0;

    for (int c = 0; c < OVERLAP_DIFF_NCASES; c++) {
        uint32_t w = overlap_diff_cases[c].w;
        const char *name = overlap_diff_cases[c].name;
        int case_bad = 0;

        memset(&s0, 0, sizeof(s0));
        for (int i = 0; i < 128; i++) {
            int32_t m = (int32_t)((i * 37 + c * 13) % 8192) - 4096;
            s0.v[i] = (float)m / 32.0f;
        }
        sr_vfpu_thread_ctrl_init(&s0); /* identity prefixes, thread-entry RCX0-7 */
        s0.vfpuCtrl[3] = 0u;
        if (strcmp(name, "vcmovt-p-cc5-set") == 0) {
            s0.vfpuCtrl[3] = 0x20u;
        } else if (strcmp(name, "vcmovt-p-cc5-clear") == 0) {
            s0.vfpuCtrl[3] = 0x02u;  /* bit 1 deliberately disagrees with bit 5 */
        } else if (strcmp(name, "vrot-p-transposed-sine-alias") == 0) {
            /* The second active lane is the aliased sine source. At 0.25,
             * sin(angle) and cos(angle) differ, so index 0 cannot stand in. */
            s0.v[20] = 0.25f;
        } else if (strcmp(name, "vzero-q-masked") == 0 || strcmp(name, "vone-q-masked") == 0) {
            s0.vfpuCtrl[2] = 0x200u;  /* mask lane 1, with all other lanes writable */
        } else if (strstr(name, "-s-scale7-positive") != NULL) {
            s0.v[32] = 0.02734375f;  /* 128 * 0.02734375 = 3.5 */
        } else if (strstr(name, "-s-scale7-negative") != NULL) {
            s0.v[32] = -0.02734375f;
        }

        s1 = s0;
        s2 = s0;
        overlap_diff_run_codegen(&s1, c);
        int kind = sr_vfpu_interp(&s2, w);
        /* vcmp is a STATE form (it writes the condition code); everything else computes. */
        CHECK(kind == SR_VFPU_COMPUTE || kind == SR_VFPU_STATE, "overlap diff interp executes");
        if (kind != SR_VFPU_COMPUTE && kind != SR_VFPU_STATE) {
            fprintf(stderr, "overlap diff case=%s op=0x%08x: interpreter returned %d, not COMPUTE or STATE\n",
                    name, w, kind);
            case_bad = 1;
        }

        for (int i = 0; i < 128 && !case_bad; i++) {
            if (s1.vi[i] != s2.vi[i]) {
                fprintf(stderr,
                        "MISMATCH overlap diff case=%s op=0x%08x: v%d codegen=0x%08x (%g) interp=0x%08x (%g)\n",
                        name, w, i, s1.vi[i], s1.v[i], s2.vi[i], s2.v[i]);
                case_bad = 1;
                break;
            }
        }
        for (int i = 0; i < 16 && !case_bad; i++) {
            if (s1.vfpuCtrl[i] != s2.vfpuCtrl[i]) {
                fprintf(stderr,
                        "MISMATCH overlap diff case=%s op=0x%08x: vfpuCtrl[%d] codegen=0x%08x interp=0x%08x\n",
                        name, w, i, s1.vfpuCtrl[i], s2.vfpuCtrl[i]);
                case_bad = 1;
                break;
            }
        }
        if (case_bad) bad = 1;
    }
    return bad;
}

static int find_overlap_diff_case(const char *name);

static int check_integer_pack_generated(void) {
    static const struct {
        const char *name;
        unsigned first;
        unsigned count;
        uint32_t result[2];
    } cases[] = {
        {"vi2c-q-byte-order", 12, 1, {0xfaab7812u}},
        {"vi2us-q-clamp", 16, 2, {0xf1352468u, 0}},
        {"vi2s-q-two-words", 16, 2, {0x789a1234u, 0xfabcabcdu}},
    };
    static const uint32_t words[] = {0x12345678u, 0x789abc31u, 0xabcdef42u, 0xfabc8152u};
    int bad = 0;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const int c = find_overlap_diff_case(cases[i].name);
        CHECKB(bad, c >= 0, "integer pack case exists");
        if (c < 0) continue;
        CpuState aot, interp;
        setup_identity_compute(&aot);
        for (unsigned j = 0; j < 128; j++) aot.vi[j] = 0xa5a5a500u + j;
        memcpy(&aot.vi[32], words, sizeof words);
        interp = aot;
        overlap_diff_run_codegen(&aot, c);
        CHECKB(bad, sr_vfpu_interp(&interp, overlap_diff_cases[c].w) == SR_VFPU_COMPUTE,
               "integer pack interpreter executes");
        CHECKB(bad, memcmp(aot.vi, interp.vi, sizeof aot.vi) == 0,
               cases[i].name);
        const unsigned first = cases[i].first;
        for (unsigned j = 0; j < 4; j++) {
            const uint32_t expected = j < cases[i].count ? cases[i].result[j] :
                                      0xa5a5a500u + first + j;
            CHECKB(bad, aot.vi[first + j] == expected, cases[i].name);
        }
    }
    return bad;
}

static int check_vhdp_signed_zero_corpus(void) {
    CpuState codegen, interp;
    setup_identity_compute(&codegen);
    /* The exotic vhdp.t case uses vs={v0,v1,v2}, vt={v16,v17,v18}, vd={v32}.
     * Every product is -0. IEEE chained addition preserves -0, while the
     * repaired ordered accumulator starts at +0 and produces +0. */
    codegen.vi[0] = 0x00000000u;
    codegen.vi[1] = 0x00000000u;
    codegen.vi[2] = 0x00000000u;
    codegen.vi[16] = 0x80000000u;
    codegen.vi[17] = 0x80000000u;
    codegen.vi[18] = 0x80000000u;
    codegen.vi[32] = 0xdeadbeefu;
    interp = codegen;

    overlap_diff_run_codegen(&codegen, OVERLAP_DIFF_VHDP_EXOTIC_INDEX);
    int kind = sr_vfpu_interp(&interp,
                              overlap_diff_cases[OVERLAP_DIFF_VHDP_EXOTIC_INDEX].w);
    CHECK(kind == SR_VFPU_COMPUTE, "vhdp signed-zero corpus executes in interpreter");
    CHECK(codegen.vi[32] == 0x00000000u,
          "ordered vhdp codegen emits positive zero for signed-zero corpus");
    CHECK(interp.vi[32] == 0x00000000u,
          "vhdp interpreter emits positive zero for signed-zero corpus");
    CHECK(codegen.vi[32] == interp.vi[32],
          "ordered vhdp codegen agrees with interpreter on signed-zero corpus");
    return codegen.vi[32] != interp.vi[32] || interp.vi[32] != 0x00000000u;
}

static float vfpu3_compare_expect(unsigned sub, float a, float b) {
    /* The stated result (issue #69 / #326) for non-NaN operands: vscmp -1/0/1, vsge and vslt
     * 1/0. Used only as the spec check, next to the lane-for-lane comparison. A NaN lane
     * follows the measured words that check_vfpu_compare_measured_words() pins. */
    if (sub == 5u) return (a < b) ? -1.0f : ((a > b) ? 1.0f : 0.0f);
    if (sub == 6u) return (a >= b) ? 1.0f : 0.0f;
    return (a < b) ? 1.0f : 0.0f;
}

static int check_vfpu3_compare_parity(void) {
    /* AOT codegen vs sr_vfpu_interp for the VFPU3 compare family (issue #326). Each vscmp,
     * vsge and vslt width (single, pair, triple, quad) runs through the generated body and
     * the production interpreter on identical state. The operand corpus holds ordinary values,
     * equal pairs, signed zeros and infinities; it holds no NaN. The console measured NaN only
     * for the five single-width NaN pairs of PSP-VFPU-CMP-001 (15 cells), which
     * check_vfpu_compare_measured_words() pins; other NaN pairs (NaN against NaN or an
     * infinity) stay unmeasured. Pass 0 gives every lane the same pair; pass 1 staggers the pairs
     * across lanes. Both lanes must leave every v[] lane and vfpuCtrl[] identical, and the
     * destination lanes must hold the stated result. */
    static const float corpus[] = {
        1.0f, -1.0f, 2.5f, -2.5f, 0.5f,   /* ordinary values */
        0.0f, -0.0f,                      /* signed zeros: equal under < and >= */
        INFINITY, -INFINITY,
    };
    enum { NC = (int)(sizeof(corpus) / sizeof(corpus[0])) };
    const int first = OVERLAP_DIFF_CMP_FIRST;
    const int count = OVERLAP_DIFF_CMP_COUNT;
    int bad = 0;

    for (int c = first; c < first + count; c++) {
        const uint32_t w = overlap_diff_cases[c].w;
        const char *name = overlap_diff_cases[c].name;
        const unsigned sub = (w >> 23) & 7u;
        const int n = vsize(w);
        uint8_t si[4], ti[4], di[4];
        vreg_idx((int)((w >> 8) & 0x7fu), n, si);
        vreg_idx((int)((w >> 16) & 0x7fu), n, ti);
        vreg_idx((int)(w & 0x7fu), n, di);

        for (int pass = 0; pass < 2; pass++) {
            int combo_bad = 0;
            for (int p = 0; p < NC * NC && !combo_bad; p++) {
                CpuState s0, s1, s2;
                float a[4], b[4];
                const int ai = p / NC, bi = p % NC;

                setup_identity_compute(&s0);
                /* Destination prefix active: saturate every lane to [-1,1]. That keeps -1/0/1 and
                 * 0/1 unchanged, and makes the consume back to identity visible in vfpuCtrl[].
                 * The S/T prefixes stay identity: no identity-valued non-0xe4 source prefix exists
                 * within the 20 prefix bits (any abs, constant or negate bit changes the value). */
                s0.vfpuCtrl[2] = 0xffu;
                for (int i = 0; i < 128; i++) s0.vi[i] = 0xa5a5a5a5u;
                for (int i = 0; i < n; i++) {
                    a[i] = pass == 0 ? corpus[ai] : corpus[(ai + i) % NC];
                    b[i] = pass == 0 ? corpus[bi] : corpus[(bi + 2 * i + 1) % NC];
                    s0.v[si[i]] = a[i];
                    s0.v[ti[i]] = b[i];
                }
                s1 = s0;
                s2 = s0;
                overlap_diff_run_codegen(&s1, c);
                if (sr_vfpu_interp(&s2, w) != SR_VFPU_COMPUTE) {
                    fprintf(stderr, "VFPU3 compare parity: %s op=0x%08x interpreter did not compute\n",
                            name, w);
                    combo_bad = 1;
                    break;
                }
                for (int i = 0; i < 128 && !combo_bad; i++) {
                    if (s1.vi[i] != s2.vi[i]) {
                        fprintf(stderr,
                                "MISMATCH vfpu3 compare parity case=%s op=0x%08x pass=%d pair=(%g,%g): "
                                "v%d codegen=0x%08x interp=0x%08x\n",
                                name, w, pass, a[0], b[0], i, s1.vi[i], s2.vi[i]);
                        combo_bad = 1;
                    }
                }
                for (int i = 0; i < 4 && !combo_bad; i++) {
                    if (s1.vfpuCtrl[i] != s2.vfpuCtrl[i]) {
                        fprintf(stderr,
                                "MISMATCH vfpu3 compare parity case=%s op=0x%08x pass=%d: "
                                "vfpuCtrl[%d] codegen=0x%08x interp=0x%08x\n",
                                name, w, pass, i, s1.vfpuCtrl[i], s2.vfpuCtrl[i]);
                        combo_bad = 1;
                    }
                }
                for (int i = 0; i < n && !combo_bad; i++) {
                    const float want = vfpu3_compare_expect(sub, a[i], b[i]);
                    if (s1.v[di[i]] != want || s2.v[di[i]] != want) {
                        fprintf(stderr,
                                "MISMATCH vfpu3 compare spec case=%s op=0x%08x pass=%d lane=%d "
                                "pair=(%g,%g): want %g codegen=%g interp=%g\n",
                                name, w, pass, i, a[i], b[i], want, s1.v[di[i]], s2.v[di[i]]);
                        combo_bad = 1;
                    }
                }
            }
            CHECK(!combo_bad, "VFPU3 compare: AOT codegen and sr_vfpu_interp agree on every width and operand pair");
            if (combo_bad) bad = 1;
        }
    }
    return bad;
}

static uint32_t vf2i(unsigned mode, unsigned scale) {
    /* Scalar vf2in/vf2iz/vf2iu/vf2id, vs=0 (physical v[0]), vd=1
     * (physical v[4]). Width bits 7/15 remain clear. */
    return (0x34u << 26) | ((16u + (mode & 3u)) << 21) |
           ((scale & 31u) << 16) | 1u;
}

/* PSP-VFPU-CONVERT-001 (PSP-3000, 2026-11-08, issue #326, probe case vfpu-convert, vf2in/vf2iz/
 * vf2iu/vf2id.s at scale 0, both lanes): a denormal input of either sign converts as zero in all four modes,
 * and a negative quiet NaN gives 0x7fffffff. The result must not depend on the host rounding mode. */
static int check_vf2i_measured_cells(void) {
    static const struct {
        const char *name;
        uint32_t input;
        unsigned mode;
        uint32_t expected;
    } vectors[] = {
        {"vf2in +denormal", 0x00000001u, 0u, 0x00000000u},
        {"vf2in -denormal", 0x80000001u, 0u, 0x00000000u},
        {"vf2iz +denormal", 0x00000001u, 1u, 0x00000000u},
        {"vf2iz -denormal", 0x80000001u, 1u, 0x00000000u},
        {"vf2iu +denormal not ceiled", 0x00000001u, 2u, 0x00000000u},
        {"vf2iu -denormal", 0x80000001u, 2u, 0x00000000u},
        {"vf2id +denormal", 0x00000001u, 3u, 0x00000000u},
        {"vf2id -denormal not floored", 0x80000001u, 3u, 0x00000000u},
        {"vf2in negative quiet NaN", 0xffc00000u, 0u, 0x7fffffffu},
    };
    static const int host_modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
    static const char *const case_names[4] = {"vf2in-s-measured", "vf2iz-s-measured",
                                              "vf2iu-s-measured", "vf2id-s-measured"};
    CpuState s;
    int bad = 0;
    const int saved_mode = fegetround();
    for (size_t m = 0; m < sizeof(host_modes) / sizeof(host_modes[0]); m++) {
        CHECK(fesetround(host_modes[m]) == 0, "host rounding mode is available for the measured vf2i cells");
        for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
            const int c = find_overlap_diff_case(case_names[vectors[i].mode]);
            CHECK(c >= 0 && overlap_diff_cases[c].w == vf2i(vectors[i].mode, 0u),
                  "measured vf2i word is in the overlap-diff header");
            if (c < 0) { bad = 1; continue; }
            CpuState aot;
            setup_identity_compute(&s);
            s.vi[0] = vectors[i].input;
            s.vi[4] = 0xa5a5a5a5u;
            aot = s;
            overlap_diff_run_codegen(&aot, c);
            CHECK(sr_vfpu_interp(&s, vf2i(vectors[i].mode, 0u)) == SR_VFPU_COMPUTE,
                  "measured vf2i cell executes through the interpreter");
            CHECKB(bad, s.vi[4] == vectors[i].expected, vectors[i].name);
            CHECKB(bad, aot.vi[4] == vectors[i].expected, vectors[i].name);
        }
    }
    if (saved_mode != -1) (void)fesetround(saved_mode);
    return bad;
}

/* PSP-VFPU-CONVERT-001 (#326): vi2f rounds INT32_MAX to 0x4f000000,
 * divides by 2^scale, and agrees lane for lane at all four widths.
 * The remaining fixed words are derived from that published rule. */
static int check_vi2f_scales(void) {
    static const uint32_t inputs[] = {0x7fffffffu, 0x80000000u, 0x00000100u, 0xffffffffu};
    static const uint32_t width_bits[] = {0u, 0x80u, 0x8000u, 0x8080u};
    static const struct {
        unsigned scale;
        uint32_t expected[4];
    } cases[] = {
        {0u,  {0x4f000000u, 0xcf000000u, 0x43800000u, 0xbf800000u}},
        {8u,  {0x4b000000u, 0xcb000000u, 0x3f800000u, 0xbb800000u}},
        {31u, {0x3f800000u, 0xbf800000u, 0x34000000u, 0xb0000000u}},
    };
    int bad = 0;
    const int saved_mode = fegetround();
    CHECKB(bad, fesetround(FE_TONEAREST) == 0, "vi2f test sets round-to-nearest");
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        for (int n = 1; n <= 4; n++) {
            CpuState s;
            uint8_t si[4], di[4];
            setup_identity_compute(&s);
            vreg_idx(0, n, si);
            vreg_idx(8, n, di);
            for (int lane = 0; lane < n; lane++) {
                s.vi[si[lane]] = inputs[lane];
                s.vi[di[lane]] = 0xa5a5a5a5u;
            }
            const uint32_t word = 0xd2800008u | (cases[c].scale << 16) | width_bits[n - 1];
            CHECKB(bad, sr_vfpu_interp(&s, word) == SR_VFPU_COMPUTE, "vi2f executes");
            for (int lane = 0; lane < n; lane++) {
                const uint32_t actual = s.vi[di[lane]], expected = cases[c].expected[lane];
                if (actual != expected)
                    fprintf(stderr, "vi2f scale %u width %d lane %d: got %08x, expected %08x\n",
                            cases[c].scale, n, lane, actual, expected);
                CHECKB(bad, actual == expected, "vi2f scaled result word");
            }
        }
    }
    if (saved_mode != -1) (void)fesetround(saved_mode);
    return bad;
}

static int check_vf2i_conversions(void) {
    static const struct {
        const char *name;
        uint32_t input;
        unsigned mode;
        unsigned scale;
        uint32_t expected;
    } vectors[] = {
        {"vf2in 0.5 ties even", 0x3f000000u, 0u, 0u, 0x00000000u},
        {"vf2in 1.5 ties even", 0x3fc00000u, 0u, 0u, 0x00000002u},
        {"vf2in 2.5 ties even", 0x40200000u, 0u, 0u, 0x00000002u},
        {"vf2in -1.5 ties even", 0xbfc00000u, 0u, 0u, 0xfffffffeu},
        {"vf2iz -2.75", 0xc0300000u, 1u, 0u, 0xfffffffeu},
        {"vf2iu -2.25", 0xc0100000u, 2u, 0u, 0xfffffffeu},
        {"vf2id -2.25", 0xc0100000u, 3u, 0u, 0xfffffffdu},
        {"vf2in scaled tie", 0x3f400000u, 0u, 1u, 0x00000002u},
        {"vf2iz largest below INTMAX", 0x3f7fffffu, 1u, 31u, 0x7fffff80u},
        {"vf2in positive overflow", 0x3f800000u, 0u, 31u, 0x7fffffffu},
        {"vf2in negative boundary", 0xbf800000u, 0u, 31u, 0x80000000u},
        {"vf2in positive infinity", 0x7f800000u, 0u, 0u, 0x7fffffffu},
        {"vf2in negative infinity", 0xff800000u, 0u, 0u, 0x80000000u},
        {"vf2in NaN", 0x7fc00000u, 0u, 0u, 0x7fffffffu},
        {"vf2in signaling NaN", 0x7f800001u, 0u, 0u, 0x7fffffffu},
        {"vf2iu largest denormal scaled", 0x007fffffu, 2u, 31u, 0x00000000u}, /* derived from the rule, not a probe cell */
    };
    static const int host_modes[] = {
        FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO,
    };
    CpuState s;
    const int saved_mode = fegetround();

    for (size_t m = 0; m < sizeof(host_modes) / sizeof(host_modes[0]); m++) {
        CHECK(fesetround(host_modes[m]) == 0, "host rounding mode is available for vf2i test");
        for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
            setup_identity_compute(&s);
            s.vi[0] = vectors[i].input;
            s.vi[4] = 0xa5a5a5a5u;
            CHECK(sr_vfpu_interp(&s, vf2i(vectors[i].mode, vectors[i].scale)) == SR_VFPU_COMPUTE,
                  "vf2i instruction executes through production fallback");
            CHECK(s.vi[4] == vectors[i].expected, vectors[i].name);
        }
    }
    setup_identity_compute(&s);
    s.vi[0] = 0x3fc00000u;
    s.vi[4] = 0xa5a5a5a5u;
    s.vfpuCtrl[2] = 1u << 8;
    CHECK(sr_vfpu_interp(&s, vf2i(0u, 0u)) == SR_VFPU_COMPUTE,
          "masked vf2i instruction executes through production fallback");
    CHECK(s.vi[4] == 0xa5a5a5a5u, "vf2i honors the destination write mask");
    CHECK(s.vfpuCtrl[0] == 0xe4u && s.vfpuCtrl[1] == 0xe4u && s.vfpuCtrl[2] == 0u,
          "masked vf2i consumes prefixes");
    if (saved_mode != -1) (void)fesetround(saved_mode);
    return 0;
}

static int check_vcmov_condition_seven(void) {
    /* vcmov is VFPU4 (jump 21); its condition 7 is always clear. PSP-VFPU-UNMODELED-001 (PSP-3000,
     * 2026-11-08): vcmovt at .s, .p and .q changed no register at VFPU_CC 0x00, 0x3f and 0x15, and
     * vcmovf.t moved its three lanes at all three. pspautotests 49ed32cd undefined.expected
     * (recorded on a PSP): vcmovt.q changes nothing and vcmovf.q, bit 20 set or not, moves all four
     * lanes at VFPU_CC 0x25 and 0x1a. Major 0x1b sub-ops 6 and 7 are not vcmov forms (see
     * check_vfpu3_compare_forms). */
    static const struct { const char *form; int moves; } rows[] = {
        {"vcmovt-s-cc7", 0}, {"vcmovt-p-cc7", 0}, {"vcmovt-q-cc7", 0},
        {"vcmovf-q-cc7", 4}, {"vcmovf-q-cc7-bit20", 4}, {"vcmovf-t-cc7-bit20", 3},
    };
    static const uint32_t cc[5] = {0x00u, 0x3fu, 0x15u, 0x25u, 0x1au};
    int bad = 0;
    for (size_t r = 0; r < sizeof(rows) / sizeof(rows[0]); r++)
        for (int k = 0; k < 5; k++) {
            const int c = find_overlap_diff_case(rows[r].form);
            CpuState before, expect, aot, interp;
            uint8_t si[4], di[4];
            setup_identity_compute(&before);
            for (int i = 0; i < 128; i++) before.vi[i] = 0x3f800000u | ((uint32_t)i << 16);
            before.vfpuCtrl[3] = cc[k];
            expect = before;
            vreg_idx(0x04, 4, si);
            vreg_idx(0x00, 4, di);
            for (int i = 0; i < rows[r].moves; i++) expect.vi[di[i]] = before.vi[si[i]];
            aot = interp = before;
            const int kind = c >= 0 ? sr_vfpu_interp(&interp, overlap_diff_cases[c].w) : -1;
            if (c >= 0) overlap_diff_run_codegen(&aot, c);
            CHECKB(bad, kind == SR_VFPU_COMPUTE && memcmp(&interp, &expect, sizeof(expect)) == 0 &&
                            memcmp(&aot, &expect, sizeof(expect)) == 0,
                   "vcmov with condition 7 reads it as clear in both lanes");
        }
    return bad;
}

static uint32_t vfpu3_single(unsigned sub, unsigned vt, unsigned vs, unsigned vd) {
    /* Major 0x1b, bits 25..23 select the op; width bits 7/15 clear (.s form). */
    return (0x1bu << 26) | ((sub & 7u) << 23) | ((vt & 0x7fu) << 16) | ((vs & 0x7fu) << 8) |
           (vd & 0x7fu);
}

static int check_vfpu3_compare_forms(void) {
    /* Major 0x1b sub-ops 5, 6 and 7 are vscmp, vsge and vslt (issue #69 root cause: they
     * were decoded as vcmovt/vcmovf before 2026-10-10). Each compares S against T per lane
     * and writes a float: vscmp -1/0/1, vsge and vslt 1/0. The NaN rows use the operands a
     * PSP-3000 measured (PSP-VFPU-CMP-001): vsge and vslt write 0.0, and vscmp orders a
     * NaN by sign and magnitude, so +NaN against 1.5 writes +1.0 and 1.5 against +NaN
     * writes -1.0. vs=0 is physical v[0], vt=2 is v[8], vd=1 is v[4]. */
    static const struct {
        unsigned sub;
        uint32_t a, b, expect;
        const char *name;
    } cases[] = {
        {6u, 0x3f800000u, 0x00000000u, 0x3f800000u, "vsge.s 1 >= 0 writes 1.0"},
        {6u, 0x00000000u, 0x00000000u, 0x3f800000u, "vsge.s 0 >= 0 writes 1.0"},
        {6u, 0xbf800000u, 0x00000000u, 0x00000000u, "vsge.s -1 >= 0 writes 0.0"},
        {6u, 0x7fc00000u, 0x3fc00000u, 0x00000000u, "vsge.s NaN >= 1.5 writes 0.0 (PSP-VFPU-CMP-001)"},
        {7u, 0xbf800000u, 0x00000000u, 0x3f800000u, "vslt.s -1 < 0 writes 1.0"},
        {7u, 0x00000000u, 0x00000000u, 0x00000000u, "vslt.s 0 < 0 writes 0.0"},
        {7u, 0x3f800000u, 0x00000000u, 0x00000000u, "vslt.s 1 < 0 writes 0.0"},
        {7u, 0x3fc00000u, 0x7fc00000u, 0x00000000u, "vslt.s 1.5 < NaN writes 0.0 (PSP-VFPU-CMP-001)"},
        {5u, 0xc0000000u, 0x00000000u, 0xbf800000u, "vscmp.s -2 vs 0 writes -1.0"},
        {5u, 0x00000000u, 0x00000000u, 0x00000000u, "vscmp.s 0 vs 0 writes 0.0"},
        {5u, 0x40400000u, 0x00000000u, 0x3f800000u, "vscmp.s 3 vs 0 writes 1.0"},
        {5u, 0x7fc00000u, 0x3fc00000u, 0x3f800000u, "vscmp.s NaN vs 1.5 writes 1.0 (PSP-VFPU-CMP-001)"},
        {5u, 0x3fc00000u, 0x7fc00000u, 0xbf800000u, "vscmp.s 1.5 vs NaN writes -1.0 (PSP-VFPU-CMP-001)"},
        {5u, 0x00000001u, 0x00000000u, 0x00000000u,
         "vscmp.s +denormal vs 0 writes 0.0 (denormal flushed, PSP-HLE-ISSUES-001)"},
        {5u, 0x80000001u, 0x00000000u, 0x00000000u,
         "vscmp.s -denormal vs 0 writes 0.0 (denormal flushed, PSP-HLE-ISSUES-001)"},
    };
    CpuState s;
    int bad = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        setup_identity_compute(&s);
        s.vi[0] = cases[i].a;
        s.vi[8] = cases[i].b;
        s.vi[4] = 0xa5a5a5a5u;
        int kind = sr_vfpu_interp(&s, vfpu3_single(cases[i].sub, 2u, 0u, 1u));
        CHECK(kind == SR_VFPU_COMPUTE, "VFPU3 compare executes through production fallback");
        CHECK(s.vi[4] == cases[i].expect, cases[i].name);
        CHECK(s.vi[0] == cases[i].a && s.vi[8] == cases[i].b, "VFPU3 compare leaves sources intact");
        CHECK(s.vfpuCtrl[0] == 0xe4u && s.vfpuCtrl[1] == 0xe4u && s.vfpuCtrl[2] == 0u,
              "VFPU3 compare consumes prefixes");
    }
    /* The destination write mask still applies. */
    setup_identity_compute(&s);
    s.vi[0] = 0x3f800000u;
    s.vi[8] = 0u;
    s.vi[4] = 0xa5a5a5a5u;
    s.vfpuCtrl[2] = 1u << 8;
    CHECK(sr_vfpu_interp(&s, vfpu3_single(6u, 2u, 0u, 1u)) == SR_VFPU_COMPUTE,
          "masked vsge.s executes through production fallback");
    CHECK(s.vi[4] == 0xa5a5a5a5u, "vsge.s honors the destination write mask");
    return bad;
}

static int check_mfvc_zero_is_noop(void) {
    /* mfv/mfvc into $zero discards the value (MIPS r0), whatever register is read, including
     * the out-of-range control number 255 of the `mfvc $zero, 255` sync idiom (0x486000ff).
     * A real GPR destination with an out-of-range control register still fails closed. */
    CpuState s;
    int bad = 0;
    setup_state(&s);
    const CpuState before = s;
    int kind = sr_vfpu_interp(&s, 0x486000ffu);
    CHECK(kind == SR_VFPU_COMPUTE, "mfvc $zero, 255 completes as a no-op");
    CHECK(memcmp(&s, &before, sizeof(s)) == 0, "mfvc $zero, 255 leaves state unchanged");
    setup_state(&s);
    kind = sr_vfpu_interp(&s, 0x486200ffu);  /* mfvc $v0, 255 */
    CHECK(kind == SR_VFPU_OTHER, "mfvc to a real GPR from control register 255 fails closed");
    return bad;
}

static int check_vasin_measured_domain_words(void) {
    /* The 14 raw-word results from two byte-identical PSP runs; see issue #69
     * and the exact fixture/method in docs/HARDWARE_ORACLE.md. */
    static const struct {
        uint32_t input;
        uint32_t result;
    } cases[] = {
        {0xBF800000u, 0xBF800000u},
        {0x3F800000u, 0x3F800000u},
        {0xBF800001u, 0xFF800001u},
        {0x3F800001u, 0x7F800001u},
        {0x3F80000Bu, 0x7F800001u},
        {0xBF80000Bu, 0xFF800001u},
        {0xBF80DABCu, 0xFF800001u},
        {0xBF82026Au, 0xFF800001u},
        {0xBF8FA2B7u, 0xFF800001u},
        {0xBF9A419Cu, 0xFF800001u},
        {0xBFB63DDAu, 0xFF800001u},
        {0xBFFB5A51u, 0xFF800001u},
        {0xBFFFFE00u, 0xFF800001u},
        {0xC0000000u, 0xFF800001u},
    };
    int bad = 0;

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        float input;
        float output;
        uint32_t actual;
        memcpy(&input, &cases[i].input, sizeof(input));
        output = sr_vfpu_asin(input);
        memcpy(&actual, &output, sizeof(actual));
        g_checks++;
        if (actual != cases[i].result) {
            g_failures++;
            bad = 1;
            fprintf(stderr,
                    "FAIL: measured VASIN word[%u] input=0x%08x "
                    "expected=0x%08x actual=0x%08x\n",
                    i, cases[i].input, cases[i].result, actual);
        }
    }
    return bad;
}

static int find_overlap_diff_case(const char *name) {
    for (int c = 0; c < OVERLAP_DIFF_NCASES; c++) {
        if (strcmp(overlap_diff_cases[c].name, name) == 0) return c;
    }
    return -1;
}

static int check_vfpu_compare_measured_words(void) {
    /* PSP-VFPU-CMP-001: the 45 result words a PSP-3000 (6.61, 2026-10-15, probe build
     * e45e667b) returned for vscmp.s, vsge.s and vslt.s S002, S000, S001 on 15 operand
     * pairs; docs/HARDWARE_ORACLE.md indexes the run. Both execution lanes run the probe's
     * own words: the AOT body tools/codegen.py emits (via the overlap-diff header) and the
     * production interpreter. vsge/vslt write 0.0 for every NaN pair; vscmp orders a NaN
     * by sign and magnitude (+NaN above, -NaN below), which the interpreter wrote as 0.0
     * before this measurement. */
    static const char *const op_case[3] = {
        "vscmp-s-measured", "vsge-s-measured", "vslt-s-measured",
    };
    static const struct {
        const char *name;
        uint32_t a, b;
        uint32_t psp[3]; /* measured word per op: vscmp.s, vsge.s, vslt.s */
    } pairs[] = {
        {"lt", 0x3fc00000u, 0x40200000u, {0xbf800000u, 0x00000000u, 0x3f800000u}},
        {"eq", 0x3fc00000u, 0x3fc00000u, {0x00000000u, 0x3f800000u, 0x00000000u}},
        {"gt", 0x40200000u, 0x3fc00000u, {0x3f800000u, 0x3f800000u, 0x00000000u}},
        {"zero-pos-neg", 0x00000000u, 0x80000000u, {0x00000000u, 0x3f800000u, 0x00000000u}},
        {"zero-neg-pos", 0x80000000u, 0x00000000u, {0x00000000u, 0x3f800000u, 0x00000000u}},
        {"nan-left-quiet", 0x7fc00000u, 0x3fc00000u, {0x3f800000u, 0x00000000u, 0x00000000u}},
        {"nan-right-quiet", 0x3fc00000u, 0x7fc00000u, {0xbf800000u, 0x00000000u, 0x00000000u}},
        {"nan-left-signal", 0x7f800001u, 0x3fc00000u, {0x3f800000u, 0x00000000u, 0x00000000u}},
        {"nan-right-signal", 0x3fc00000u, 0x7f800001u, {0xbf800000u, 0x00000000u, 0x00000000u}},
        {"nan-left-negative", 0xffc00000u, 0x3fc00000u, {0xbf800000u, 0x00000000u, 0x00000000u}},
        {"inf-pos-neg", 0x7f800000u, 0xff800000u, {0x3f800000u, 0x3f800000u, 0x00000000u}},
        {"inf-neg-pos", 0xff800000u, 0x7f800000u, {0xbf800000u, 0x00000000u, 0x3f800000u}},
        {"inf-pos-pos", 0x7f800000u, 0x7f800000u, {0x00000000u, 0x3f800000u, 0x00000000u}},
        {"inf-neg-neg", 0xff800000u, 0xff800000u, {0x00000000u, 0x3f800000u, 0x00000000u}},
        {"inf-pos-finite", 0x7f800000u, 0x3fc00000u, {0x3f800000u, 0x3f800000u, 0x00000000u}},
    };
    int bad = 0;
    for (int op = 0; op < 3; op++) {
        const int c = find_overlap_diff_case(op_case[op]);
        CHECK(c >= 0, "measured VFPU compare word is in the overlap-diff header");
        if (c < 0) { bad = 1; continue; }
        const uint32_t w = overlap_diff_cases[c].w;
        uint8_t si[4], ti[4], di[4];
        vreg_idx((int)((w >> 8) & 0x7fu), 1, si);
        vreg_idx((int)((w >> 16) & 0x7fu), 1, ti);
        vreg_idx((int)(w & 0x7fu), 1, di);
        for (size_t p = 0; p < sizeof(pairs) / sizeof(pairs[0]); p++) {
            CpuState aot, interp;
            setup_identity_compute(&aot);
            aot.vi[si[0]] = pairs[p].a;
            aot.vi[ti[0]] = pairs[p].b;
            aot.vi[di[0]] = 0x7a5a5a5au; /* the probe's sentinel */
            interp = aot;
            overlap_diff_run_codegen(&aot, c);
            const int kind = sr_vfpu_interp(&interp, w);
            const uint32_t want = pairs[p].psp[op];
            g_checks++;
            if (kind != SR_VFPU_COMPUTE || aot.vi[di[0]] != want || interp.vi[di[0]] != want ||
                memcmp(aot.vi, interp.vi, sizeof(aot.vi)) != 0 ||
                memcmp(aot.vfpuCtrl, interp.vfpuCtrl, sizeof(aot.vfpuCtrl)) != 0) {
                g_failures++;
                bad = 1;
                fprintf(stderr,
                        "FAIL: PSP-VFPU-CMP-001 %s-%s a=0x%08x b=0x%08x psp=0x%08x "
                        "aot=0x%08x interp=0x%08x kind=%d\n",
                        op_case[op], pairs[p].name, pairs[p].a, pairs[p].b, want,
                        aot.vi[di[0]], interp.vi[di[0]], kind);
            }
        }
    }
    return bad;
}

static int check_vscmp_hle_issues_cells(void) {
    /* PSP-HLE-ISSUES-001 (PSP-3000, 6.61, 2026-10-24, probe case hle-issues-batch, PR #1269;
     * captured from da97b2c0 without a runner envelope, so not acceptance-eligible): the
     * probe's own vscmp.s/.p/.t/.q C200, C000, C100 and vscmp.q C200, C000, C000 words over
     * its six operand sets (tests/fixtures/psp_oracle/probe_hle_issues.c). docs/HARDWARE_ORACLE.md
     * states the result of all 30 cells, identical on both passes: per lane, -1, 0 or +1 in
     * sign-magnitude integer order of the bit patterns, with denormals flushed to zero,
     * +0 equal to -0 and NaNs above infinity by bit pattern, at every width, and VFPU_CC not
     * written. The want[] words below are that rule applied to each lane; the same-register
     * form compares every lane with itself and writes 0.0. Both execution lanes run each
     * word: the AOT body tools/codegen.py emits (via the overlap-diff header) and the
     * production interpreter. Lanes past the width and every other register keep their
     * values. The denorm-finite set failed before the denormal flush: the host compare
     * ordered 0x00000001 above 0 and 0x80000001 below it. */
    static const struct {
        const char *name;
        uint32_t vs[4], vt[4], want[4];
    } sets[] = {
        {"qnan-inf", {0x7fc00000u, 0x7fc00000u, 0x7f800000u, 0xff800000u},
         {0x7fc00000u, 0x7f800000u, 0x7fc00000u, 0x7fc00000u},
         {0x00000000u, 0x3f800000u, 0xbf800000u, 0xbf800000u}},
        {"nan-kinds", {0x7f800001u, 0xffc00000u, 0x7fffffffu, 0x7f800001u},
         {0x3f800000u, 0xbf800000u, 0x7fffffffu, 0xff800001u},
         {0x3f800000u, 0xbf800000u, 0x00000000u, 0x3f800000u}},
        {"inf-inf", {0x7f800000u, 0xff800000u, 0x7f800000u, 0xff800000u},
         {0x7f800000u, 0xff800000u, 0xff800000u, 0x7f800000u},
         {0x00000000u, 0x00000000u, 0x3f800000u, 0xbf800000u}},
        {"zero-nan", {0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u},
         {0x80000000u, 0x00000000u, 0x7fc00000u, 0xffc00000u},
         {0x00000000u, 0x00000000u, 0xbf800000u, 0x3f800000u}},
        {"denorm-finite", {0x00000001u, 0x80000001u, 0x40400000u, 0x40000000u},
         {0x00000000u, 0x00000000u, 0x40000000u, 0x40400000u},
         {0x00000000u, 0x00000000u, 0x3f800000u, 0xbf800000u}},
        {"nan-mixed", {0x7f800001u, 0x3f800000u, 0x7fc00000u, 0xff800000u},
         {0xff800001u, 0x7f800001u, 0xff800000u, 0x7fc00000u},
         {0x3f800000u, 0xbf800000u, 0x3f800000u, 0xbf800000u}},
    };
    static const char *const forms[] = {
        "vscmp-s-issues", "vscmp-p-issues", "vscmp-t-issues", "vscmp-q-issues",
        "vscmp-q-same-issues",
    };
    int bad = 0;
    for (size_t f = 0; f < sizeof(forms) / sizeof(forms[0]); f++) {
        const int c = find_overlap_diff_case(forms[f]);
        CHECK(c >= 0, "PSP-HLE-ISSUES-001 vscmp word is in the overlap-diff header");
        if (c < 0) { bad = 1; continue; }
        const uint32_t w = overlap_diff_cases[c].w;
        const int n = vsize(w);
        const int same = ((w >> 8) & 0x7fu) == ((w >> 16) & 0x7fu);
        uint8_t si[4], ti[4], di[4];
        vreg_idx((int)((w >> 8) & 0x7fu), n, si);
        vreg_idx((int)((w >> 16) & 0x7fu), n, ti);
        vreg_idx((int)(w & 0x7fu), n, di);
        for (size_t p = 0; p < sizeof(sets) / sizeof(sets[0]); p++) {
            CpuState before, aot, interp;
            setup_identity_compute(&before);
            for (int i = 0; i < 128; i++) before.vi[i] = 0x3f800000u | ((uint32_t)i << 16);
            before.vfpuCtrl[3] = 0x5au; /* VFPU_CC preset: vscmp must leave it */
            for (int l = 0; l < n; l++) {
                before.vi[si[l]] = sets[p].vs[l];
                if (!same) before.vi[ti[l]] = sets[p].vt[l];
            }
            aot = before;
            interp = before;
            overlap_diff_run_codegen(&aot, c);
            const int kind = sr_vfpu_interp(&interp, w);
            CpuState want = before;
            for (int l = 0; l < n; l++) want.vi[di[l]] = same ? 0x00000000u : sets[p].want[l];
            g_checks++;
            if (kind != SR_VFPU_COMPUTE || memcmp(aot.vi, want.vi, sizeof(want.vi)) != 0 ||
                memcmp(interp.vi, want.vi, sizeof(want.vi)) != 0 || aot.vfpuCtrl[3] != 0x5au ||
                memcmp(aot.vfpuCtrl, interp.vfpuCtrl, sizeof(aot.vfpuCtrl)) != 0) {
                g_failures++;
                bad = 1;
                for (int l = 0; l < n; l++) {
                    fprintf(stderr,
                            "FAIL: PSP-HLE-ISSUES-001 %s-%s lane %d a=0x%08x b=0x%08x "
                            "psp=0x%08x aot=0x%08x interp=0x%08x kind=%d\n",
                            forms[f], sets[p].name, l, before.vi[si[l]], before.vi[ti[l]],
                            want.vi[di[l]], aot.vi[di[l]], interp.vi[di[l]], kind);
                }
            }
        }
    }
    return bad;
}

/* vsrt1-4 against PSP-VFPU-SORT-001 (PSP-3000, 2026-10-29, issue #326): every pass-0 cell of
 * the measured stream, whose second pass was identical, through the production interpreter
 * on vsrtN.q C200, C000 with the operand set in C000 and the S prefix in force. Only C200
 * may change, the prefix is consumed and VFPU_CC is untouched. */
static int check_psp_measured_sort(void) {
    static const uint32_t ops[24][4] = {
        {0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u},
        {0x40800000u, 0x40400000u, 0x40000000u, 0x3f800000u},
        {0x40000000u, 0x3f800000u, 0x40800000u, 0x40400000u},
        {0xbf800000u, 0x3f800000u, 0xc0000000u, 0x40000000u},
        {0x40a00000u, 0x40a00000u, 0x40a00000u, 0x40a00000u},
        {0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},
        {0x80000000u, 0x00000000u, 0x00000000u, 0x80000000u},
        {0x7fc00000u, 0x3f800000u, 0x3f800000u, 0x7fc00000u},
        {0x3f800000u, 0x7fc00000u, 0x7fc00000u, 0x3f800000u},
        {0xffc00000u, 0x3f800000u, 0x3f800000u, 0xffc00000u},
        {0x7f800001u, 0xbf800000u, 0xbf800000u, 0x7f800001u},
        {0x7fc00000u, 0xffc00000u, 0xffc00000u, 0x7fc00000u},
        {0x7fc12345u, 0x7fc00001u, 0x7fc00001u, 0x7fc12345u},
        {0x7f800000u, 0xff800000u, 0xff800000u, 0x7f800000u},
        {0x7f800000u, 0x7fc00000u, 0x7fc00000u, 0x7f800000u},
        {0xff800000u, 0x3f800000u, 0x3f800000u, 0xff800000u},
        {0x00000001u, 0x00000000u, 0x00000000u, 0x00000001u},
        {0x80000001u, 0x00000000u, 0x00000000u, 0x80000001u},
        {0x00000001u, 0x80000001u, 0x80000001u, 0x00000001u},
        {0x00000001u, 0x00000002u, 0x00000002u, 0x00000001u},
        {0x3f800000u, 0x3f800001u, 0x3f800001u, 0x3f800000u},
        {0x7f7fffffu, 0x7f800000u, 0x7f800000u, 0x7f7fffffu},
        {0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u},
        {0xc0000000u, 0xbf800000u, 0x3f800000u, 0x40000000u},
    };
    /* want[form][prefix][set]: vsrt1-4, prefix none / negate-all / wzyx lanes 0,2 negated */
    static const uint32_t want[4][3][24][4] = {
        {
            {
                {0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u}, {0x40400000u, 0x40800000u, 0x3f800000u, 0x40000000u},
                {0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u}, {0xbf800000u, 0x3f800000u, 0xc0000000u, 0x40000000u},
                {0x40a00000u, 0x40a00000u, 0x40a00000u, 0x40a00000u}, {0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u},
                {0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u}, {0x3f800000u, 0x7fc00000u, 0x3f800000u, 0x7fc00000u},
                {0x3f800000u, 0x7fc00000u, 0x3f800000u, 0x7fc00000u}, {0xffc00000u, 0x3f800000u, 0xffc00000u, 0x3f800000u},
                {0xbf800000u, 0x7f800001u, 0xbf800000u, 0x7f800001u}, {0xffc00000u, 0x7fc00000u, 0xffc00000u, 0x7fc00000u},
                {0x7fc00001u, 0x7fc12345u, 0x7fc00001u, 0x7fc12345u}, {0xff800000u, 0x7f800000u, 0xff800000u, 0x7f800000u},
                {0x7f800000u, 0x7fc00000u, 0x7f800000u, 0x7fc00000u}, {0xff800000u, 0x3f800000u, 0xff800000u, 0x3f800000u},
                {0x00000001u, 0x00000001u, 0x00000000u, 0x00000000u}, {0x80000001u, 0x80000001u, 0x00000000u, 0x00000000u},
                {0x00000001u, 0x00000001u, 0x80000001u, 0x80000001u}, {0x00000001u, 0x00000001u, 0x00000002u, 0x00000002u},
                {0x3f800000u, 0x3f800001u, 0x3f800000u, 0x3f800001u}, {0x7f7fffffu, 0x7f800000u, 0x7f7fffffu, 0x7f800000u},
                {0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u}, {0xc0000000u, 0xbf800000u, 0x3f800000u, 0x40000000u},
            },
            {
                {0xbf800000u, 0x3f800000u, 0xc0400000u, 0x40400000u}, {0xc0800000u, 0x40800000u, 0xc0000000u, 0x40000000u},
                {0xc0000000u, 0x40000000u, 0xc0800000u, 0x40800000u}, {0x3f800000u, 0xbf800000u, 0x40000000u, 0xc0000000u},
                {0xc0a00000u, 0x40a00000u, 0xc0a00000u, 0x40a00000u}, {0x80000000u, 0x00000000u, 0x00000000u, 0x80000000u},
                {0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u}, {0xffc00000u, 0x7fc00000u, 0xbf800000u, 0x3f800000u},
                {0xbf800000u, 0x3f800000u, 0xffc00000u, 0x7fc00000u}, {0x3f800000u, 0xbf800000u, 0xffc00000u, 0x7fc00000u},
                {0xff800001u, 0x7f800001u, 0x3f800000u, 0xbf800000u}, {0xffc00000u, 0x7fc00000u, 0x7fc00000u, 0xffc00000u},
                {0xffc12345u, 0x7fc12345u, 0xffc00001u, 0x7fc00001u}, {0xff800000u, 0x7f800000u, 0x7f800000u, 0xff800000u},
                {0xff800000u, 0x7f800000u, 0xffc00000u, 0x7fc00000u}, {0x3f800000u, 0xbf800000u, 0xff800000u, 0x7f800000u},
                {0x80000001u, 0x00000001u, 0x80000000u, 0x00000000u}, {0x00000001u, 0x80000001u, 0x80000000u, 0x00000000u},
                {0x80000001u, 0x00000001u, 0x00000001u, 0x80000001u}, {0x80000001u, 0x00000001u, 0x80000002u, 0x00000002u},
                {0xbf800000u, 0x3f800000u, 0xbf800001u, 0x3f800001u}, {0xff7fffffu, 0x7f7fffffu, 0xff800000u, 0x7f800000u},
                {0xbf800000u, 0x3f800000u, 0x80000000u, 0x00000000u}, {0xbf800000u, 0x3f800000u, 0xbf800000u, 0x3f800000u},
            },
            {
                {0xc0800000u, 0x40400000u, 0xc0000000u, 0x40400000u}, {0xbf800000u, 0x40800000u, 0xc0400000u, 0x40800000u},
                {0xc0400000u, 0x40800000u, 0xbf800000u, 0x40800000u}, {0xc0000000u, 0xbf800000u, 0xbf800000u, 0xbf800000u},
                {0xc0a00000u, 0x40a00000u, 0xc0a00000u, 0x40a00000u}, {0x80000000u, 0x00000000u, 0x00000000u, 0x80000000u},
                {0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u}, {0xffc00000u, 0x7fc00000u, 0xbf800000u, 0x7fc00000u},
                {0xbf800000u, 0x7fc00000u, 0xffc00000u, 0x7fc00000u}, {0x3f800000u, 0x3f800000u, 0xffc00000u, 0x3f800000u},
                {0xff800001u, 0x7f800001u, 0x3f800000u, 0x7f800001u}, {0xffc00000u, 0x7fc00000u, 0x7fc00000u, 0x7fc00000u},
                {0xffc12345u, 0x7fc12345u, 0xffc00001u, 0x7fc12345u}, {0xff800000u, 0x7f800000u, 0x7f800000u, 0x7f800000u},
                {0xff800000u, 0x7fc00000u, 0xffc00000u, 0x7fc00000u}, {0x3f800000u, 0x3f800000u, 0xff800000u, 0x3f800000u},
                {0x80000001u, 0x00000001u, 0x80000000u, 0x00000000u}, {0x00000001u, 0x80000001u, 0x80000000u, 0x00000000u},
                {0x80000001u, 0x00000001u, 0x00000001u, 0x80000001u}, {0x80000001u, 0x00000001u, 0x80000002u, 0x00000002u},
                {0xbf800000u, 0x3f800001u, 0xbf800001u, 0x3f800001u}, {0xff7fffffu, 0x7f800000u, 0xff800000u, 0x7f800000u},
                {0x80000000u, 0x3f800000u, 0xbf800000u, 0x3f800000u}, {0xc0000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
            },
        },
        {
            {
                {0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u}, {0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u},
                {0x40000000u, 0x3f800000u, 0x40800000u, 0x40400000u}, {0xbf800000u, 0xc0000000u, 0x3f800000u, 0x40000000u},
                {0x40a00000u, 0x40a00000u, 0x40a00000u, 0x40a00000u}, {0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},
                {0x80000000u, 0x00000000u, 0x00000000u, 0x80000000u}, {0x7fc00000u, 0x3f800000u, 0x3f800000u, 0x7fc00000u},
                {0x3f800000u, 0x7fc00000u, 0x7fc00000u, 0x3f800000u}, {0xffc00000u, 0x3f800000u, 0x3f800000u, 0xffc00000u},
                {0x7f800001u, 0xbf800000u, 0xbf800000u, 0x7f800001u}, {0x7fc00000u, 0xffc00000u, 0xffc00000u, 0x7fc00000u},
                {0x7fc12345u, 0x7fc00001u, 0x7fc00001u, 0x7fc12345u}, {0x7f800000u, 0xff800000u, 0xff800000u, 0x7f800000u},
                {0x7f800000u, 0x7fc00000u, 0x7fc00000u, 0x7f800000u}, {0xff800000u, 0x3f800000u, 0x3f800000u, 0xff800000u},
                {0x00000001u, 0x00000000u, 0x00000000u, 0x00000001u}, {0x80000001u, 0x00000000u, 0x00000000u, 0x80000001u},
                {0x00000001u, 0x80000001u, 0x80000001u, 0x00000001u}, {0x00000001u, 0x00000002u, 0x00000002u, 0x00000001u},
                {0x3f800000u, 0x3f800001u, 0x3f800001u, 0x3f800000u}, {0x7f7fffffu, 0x7f800000u, 0x7f800000u, 0x7f7fffffu},
                {0x00000000u, 0x00000000u, 0x3f800000u, 0x3f800000u}, {0xc0000000u, 0xbf800000u, 0x3f800000u, 0x40000000u},
            },
            {
                {0xbf800000u, 0xc0000000u, 0x40000000u, 0x3f800000u}, {0xc0800000u, 0xc0400000u, 0x40400000u, 0x40800000u},
                {0xc0000000u, 0xbf800000u, 0x3f800000u, 0x40000000u}, {0x3f800000u, 0xc0000000u, 0x40000000u, 0xbf800000u},
                {0xc0a00000u, 0xc0a00000u, 0x40a00000u, 0x40a00000u}, {0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u},
                {0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u}, {0xffc00000u, 0xbf800000u, 0x3f800000u, 0x7fc00000u},
                {0xbf800000u, 0xffc00000u, 0x7fc00000u, 0x3f800000u}, {0xffc00000u, 0xbf800000u, 0x3f800000u, 0x7fc00000u},
                {0xff800001u, 0xbf800000u, 0x3f800000u, 0x7f800001u}, {0xffc00000u, 0xffc00000u, 0x7fc00000u, 0x7fc00000u},
                {0xffc12345u, 0xffc00001u, 0x7fc00001u, 0x7fc12345u}, {0xff800000u, 0xff800000u, 0x7f800000u, 0x7f800000u},
                {0xff800000u, 0xffc00000u, 0x7fc00000u, 0x7f800000u}, {0xff800000u, 0xbf800000u, 0x3f800000u, 0x7f800000u},
                {0x80000001u, 0x80000000u, 0x00000000u, 0x00000001u}, {0x00000001u, 0x80000000u, 0x00000000u, 0x80000001u},
                {0x80000001u, 0x00000001u, 0x80000001u, 0x00000001u}, {0x80000001u, 0x80000002u, 0x00000002u, 0x00000001u},
                {0xbf800000u, 0xbf800001u, 0x3f800001u, 0x3f800000u}, {0xff7fffffu, 0xff800000u, 0x7f800000u, 0x7f7fffffu},
                {0xbf800000u, 0xbf800000u, 0x3f800000u, 0x3f800000u}, {0x40000000u, 0x3f800000u, 0xbf800000u, 0xc0000000u},
            },
            {
                {0xc0800000u, 0x40400000u, 0x40000000u, 0x3f800000u}, {0xbf800000u, 0x40000000u, 0x40400000u, 0x40800000u},
                {0xc0400000u, 0x40800000u, 0x3f800000u, 0x40000000u}, {0xc0000000u, 0xc0000000u, 0x3f800000u, 0xbf800000u},
                {0xc0a00000u, 0x40a00000u, 0x40a00000u, 0x40a00000u}, {0x80000000u, 0x80000000u, 0x80000000u, 0x00000000u},
                {0x00000000u, 0x00000000u, 0x00000000u, 0x80000000u}, {0xffc00000u, 0x3f800000u, 0x3f800000u, 0x7fc00000u},
                {0xbf800000u, 0x7fc00000u, 0x7fc00000u, 0x3f800000u}, {0xffc00000u, 0x3f800000u, 0x3f800000u, 0xffc00000u},
                {0xff800001u, 0xbf800000u, 0x3f800000u, 0x7f800001u}, {0xffc00000u, 0xffc00000u, 0x7fc00000u, 0x7fc00000u},
                {0xffc12345u, 0x7fc00001u, 0x7fc00001u, 0x7fc12345u}, {0xff800000u, 0xff800000u, 0x7f800000u, 0x7f800000u},
                {0xff800000u, 0x7fc00000u, 0x7fc00000u, 0x7f800000u}, {0xff800000u, 0x3f800000u, 0x3f800000u, 0xff800000u},
                {0x80000001u, 0x00000000u, 0x00000000u, 0x00000001u}, {0x00000001u, 0x00000000u, 0x00000000u, 0x80000001u},
                {0x80000001u, 0x80000001u, 0x80000001u, 0x00000001u}, {0x80000001u, 0x00000002u, 0x00000002u, 0x00000001u},
                {0xbf800000u, 0x3f800001u, 0x3f800001u, 0x3f800000u}, {0xff7fffffu, 0x7f800000u, 0x7f800000u, 0x7f7fffffu},
                {0x80000000u, 0x00000000u, 0x3f800000u, 0x3f800000u}, {0xc0000000u, 0x3f800000u, 0x3f800000u, 0xc0000000u},
            },
        },
        {
            {
                {0x40000000u, 0x3f800000u, 0x40800000u, 0x40400000u}, {0x40800000u, 0x40400000u, 0x40000000u, 0x3f800000u},
                {0x40000000u, 0x3f800000u, 0x40800000u, 0x40400000u}, {0x3f800000u, 0xbf800000u, 0x40000000u, 0xc0000000u},
                {0x40a00000u, 0x40a00000u, 0x40a00000u, 0x40a00000u}, {0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
                {0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u}, {0x7fc00000u, 0x3f800000u, 0x7fc00000u, 0x3f800000u},
                {0x7fc00000u, 0x3f800000u, 0x7fc00000u, 0x3f800000u}, {0x3f800000u, 0xffc00000u, 0x3f800000u, 0xffc00000u},
                {0x7f800001u, 0xbf800000u, 0x7f800001u, 0xbf800000u}, {0x7fc00000u, 0xffc00000u, 0x7fc00000u, 0xffc00000u},
                {0x7fc12345u, 0x7fc00001u, 0x7fc12345u, 0x7fc00001u}, {0x7f800000u, 0xff800000u, 0x7f800000u, 0xff800000u},
                {0x7fc00000u, 0x7f800000u, 0x7fc00000u, 0x7f800000u}, {0x3f800000u, 0xff800000u, 0x3f800000u, 0xff800000u},
                {0x00000000u, 0x00000000u, 0x00000001u, 0x00000001u}, {0x00000000u, 0x00000000u, 0x80000001u, 0x80000001u},
                {0x80000001u, 0x80000001u, 0x00000001u, 0x00000001u}, {0x00000002u, 0x00000002u, 0x00000001u, 0x00000001u},
                {0x3f800001u, 0x3f800000u, 0x3f800001u, 0x3f800000u}, {0x7f800000u, 0x7f7fffffu, 0x7f800000u, 0x7f7fffffu},
                {0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u}, {0xbf800000u, 0xc0000000u, 0x40000000u, 0x3f800000u},
            },
            {
                {0x40000000u, 0xc0000000u, 0x40800000u, 0xc0800000u}, {0x40400000u, 0xc0400000u, 0x3f800000u, 0xbf800000u},
                {0x3f800000u, 0xbf800000u, 0x40400000u, 0xc0400000u}, {0x3f800000u, 0xbf800000u, 0x40000000u, 0xc0000000u},
                {0x40a00000u, 0xc0a00000u, 0x40a00000u, 0xc0a00000u}, {0x80000000u, 0x00000000u, 0x00000000u, 0x80000000u},
                {0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u}, {0x3f800000u, 0xbf800000u, 0x7fc00000u, 0xffc00000u},
                {0x7fc00000u, 0xffc00000u, 0x3f800000u, 0xbf800000u}, {0x7fc00000u, 0xffc00000u, 0xbf800000u, 0x3f800000u},
                {0xbf800000u, 0x3f800000u, 0x7f800001u, 0xff800001u}, {0xffc00000u, 0x7fc00000u, 0x7fc00000u, 0xffc00000u},
                {0x7fc00001u, 0xffc00001u, 0x7fc12345u, 0xffc12345u}, {0xff800000u, 0x7f800000u, 0x7f800000u, 0xff800000u},
                {0x7fc00000u, 0xffc00000u, 0x7f800000u, 0xff800000u}, {0x7f800000u, 0xff800000u, 0xbf800000u, 0x3f800000u},
                {0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u}, {0x00000000u, 0x80000000u, 0x80000001u, 0x00000001u},
                {0x80000001u, 0x00000001u, 0x00000001u, 0x80000001u}, {0x00000002u, 0x80000002u, 0x00000001u, 0x80000001u},
                {0x3f800001u, 0xbf800001u, 0x3f800000u, 0xbf800000u}, {0x7f800000u, 0xff800000u, 0x7f7fffffu, 0xff7fffffu},
                {0x3f800000u, 0xbf800000u, 0x00000000u, 0x80000000u}, {0x40000000u, 0xc0000000u, 0x40000000u, 0xc0000000u},
            },
            {
                {0x40000000u, 0x3f800000u, 0x40800000u, 0x3f800000u}, {0x40400000u, 0x40000000u, 0x3f800000u, 0x40000000u},
                {0x3f800000u, 0x40000000u, 0x40400000u, 0x40000000u}, {0x3f800000u, 0xc0000000u, 0x40000000u, 0xc0000000u},
                {0x40a00000u, 0x40a00000u, 0x40a00000u, 0x40a00000u}, {0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
                {0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u}, {0x3f800000u, 0x3f800000u, 0x7fc00000u, 0x3f800000u},
                {0x7fc00000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x7fc00000u, 0xffc00000u, 0xbf800000u, 0xffc00000u},
                {0xbf800000u, 0xbf800000u, 0x7f800001u, 0xbf800000u}, {0xffc00000u, 0xffc00000u, 0x7fc00000u, 0xffc00000u},
                {0x7fc00001u, 0x7fc00001u, 0x7fc12345u, 0x7fc00001u}, {0xff800000u, 0xff800000u, 0x7f800000u, 0xff800000u},
                {0x7fc00000u, 0x7f800000u, 0x7f800000u, 0x7f800000u}, {0x7f800000u, 0xff800000u, 0xbf800000u, 0xff800000u},
                {0x00000000u, 0x00000000u, 0x00000001u, 0x00000001u}, {0x00000000u, 0x00000000u, 0x80000001u, 0x80000001u},
                {0x80000001u, 0x80000001u, 0x00000001u, 0x00000001u}, {0x00000002u, 0x00000002u, 0x00000001u, 0x00000001u},
                {0x3f800001u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x7f800000u, 0x7f7fffffu, 0x7f7fffffu, 0x7f7fffffu},
                {0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0xbf800000u, 0xc0000000u, 0x40000000u, 0xc0000000u},
            },
        },
        {
            {
                {0x40800000u, 0x40400000u, 0x40000000u, 0x3f800000u}, {0x40800000u, 0x40400000u, 0x40000000u, 0x3f800000u},
                {0x40400000u, 0x40800000u, 0x3f800000u, 0x40000000u}, {0x40000000u, 0x3f800000u, 0xc0000000u, 0xbf800000u},
                {0x40a00000u, 0x40a00000u, 0x40a00000u, 0x40a00000u}, {0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},
                {0x80000000u, 0x00000000u, 0x00000000u, 0x80000000u}, {0x7fc00000u, 0x3f800000u, 0x3f800000u, 0x7fc00000u},
                {0x3f800000u, 0x7fc00000u, 0x7fc00000u, 0x3f800000u}, {0xffc00000u, 0x3f800000u, 0x3f800000u, 0xffc00000u},
                {0x7f800001u, 0xbf800000u, 0xbf800000u, 0x7f800001u}, {0x7fc00000u, 0xffc00000u, 0xffc00000u, 0x7fc00000u},
                {0x7fc12345u, 0x7fc00001u, 0x7fc00001u, 0x7fc12345u}, {0x7f800000u, 0xff800000u, 0xff800000u, 0x7f800000u},
                {0x7f800000u, 0x7fc00000u, 0x7fc00000u, 0x7f800000u}, {0xff800000u, 0x3f800000u, 0x3f800000u, 0xff800000u},
                {0x00000001u, 0x00000000u, 0x00000000u, 0x00000001u}, {0x80000001u, 0x00000000u, 0x00000000u, 0x80000001u},
                {0x00000001u, 0x80000001u, 0x80000001u, 0x00000001u}, {0x00000001u, 0x00000002u, 0x00000002u, 0x00000001u},
                {0x3f800000u, 0x3f800001u, 0x3f800001u, 0x3f800000u}, {0x7f7fffffu, 0x7f800000u, 0x7f800000u, 0x7f7fffffu},
                {0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u}, {0x40000000u, 0x3f800000u, 0xbf800000u, 0xc0000000u},
            },
            {
                {0x40800000u, 0x40400000u, 0xc0400000u, 0xc0800000u}, {0x3f800000u, 0x40000000u, 0xc0000000u, 0xbf800000u},
                {0x40400000u, 0x40800000u, 0xc0800000u, 0xc0400000u}, {0x40000000u, 0xbf800000u, 0x3f800000u, 0xc0000000u},
                {0x40a00000u, 0x40a00000u, 0xc0a00000u, 0xc0a00000u}, {0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u},
                {0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u}, {0x7fc00000u, 0x3f800000u, 0xbf800000u, 0xffc00000u},
                {0x3f800000u, 0x7fc00000u, 0xffc00000u, 0xbf800000u}, {0x7fc00000u, 0x3f800000u, 0xbf800000u, 0xffc00000u},
                {0x7f800001u, 0x3f800000u, 0xbf800000u, 0xff800001u}, {0x7fc00000u, 0x7fc00000u, 0xffc00000u, 0xffc00000u},
                {0x7fc12345u, 0x7fc00001u, 0xffc00001u, 0xffc12345u}, {0x7f800000u, 0x7f800000u, 0xff800000u, 0xff800000u},
                {0x7f800000u, 0x7fc00000u, 0xffc00000u, 0xff800000u}, {0x7f800000u, 0x3f800000u, 0xbf800000u, 0xff800000u},
                {0x00000001u, 0x00000000u, 0x80000000u, 0x80000001u}, {0x80000001u, 0x00000000u, 0x80000000u, 0x00000001u},
                {0x00000001u, 0x80000001u, 0x00000001u, 0x80000001u}, {0x00000001u, 0x00000002u, 0x80000002u, 0x80000001u},
                {0x3f800000u, 0x3f800001u, 0xbf800001u, 0xbf800000u}, {0x7f7fffffu, 0x7f800000u, 0xff800000u, 0xff7fffffu},
                {0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u}, {0x40000000u, 0x3f800000u, 0xbf800000u, 0xc0000000u},
            },
            {
                {0x40800000u, 0x40400000u, 0xc0000000u, 0x3f800000u}, {0x3f800000u, 0x40000000u, 0xc0400000u, 0x40800000u},
                {0x40400000u, 0x40800000u, 0xbf800000u, 0x40000000u}, {0x40000000u, 0xc0000000u, 0xbf800000u, 0xbf800000u},
                {0x40a00000u, 0x40a00000u, 0xc0a00000u, 0x40a00000u}, {0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
                {0x80000000u, 0x00000000u, 0x80000000u, 0x80000000u}, {0x7fc00000u, 0x3f800000u, 0xbf800000u, 0x7fc00000u},
                {0x3f800000u, 0x7fc00000u, 0xffc00000u, 0x3f800000u}, {0x7fc00000u, 0x3f800000u, 0xbf800000u, 0xffc00000u},
                {0x7f800001u, 0xbf800000u, 0xbf800000u, 0x7f800001u}, {0x7fc00000u, 0xffc00000u, 0xffc00000u, 0x7fc00000u},
                {0x7fc12345u, 0x7fc00001u, 0xffc00001u, 0x7fc12345u}, {0x7f800000u, 0xff800000u, 0xff800000u, 0x7f800000u},
                {0x7f800000u, 0x7fc00000u, 0xffc00000u, 0x7f800000u}, {0x7f800000u, 0x3f800000u, 0xbf800000u, 0xff800000u},
                {0x00000001u, 0x00000000u, 0x80000000u, 0x00000001u}, {0x80000001u, 0x00000000u, 0x80000000u, 0x80000001u},
                {0x00000001u, 0x80000001u, 0x00000001u, 0x00000001u}, {0x00000001u, 0x00000002u, 0x80000002u, 0x00000001u},
                {0x3f800000u, 0x3f800001u, 0xbf800001u, 0x3f800000u}, {0x7f7fffffu, 0x7f800000u, 0xff800000u, 0x7f7fffffu},
                {0x00000000u, 0x00000000u, 0xbf800000u, 0x3f800000u}, {0x40000000u, 0x3f800000u, 0xbf800000u, 0xc0000000u},
            },
        },
    };
    static const uint32_t words[4] = {0xd0408088u, 0xd0418088u, 0xd0488088u, 0xd0498088u};
    static const uint32_t prefixes[3] = {0xe4u, 0xf00e4u, 0x5001bu};
    int bad = 0;
    for (int f = 0; f < 4; f++) {
        for (int p = 0; p < 3; p++) {
            for (int i = 0; i < 24; i++) {
                CpuState s, before;
                uint8_t si[4], di[4];
                setup_identity_compute(&s);
                for (int r = 0; r < 128; r++) s.vi[r] = 0x3f800000u | ((uint32_t)r << 16);
                vreg_idx(0x00, 4, si);                     /* C000.q */
                vreg_idx(0x08, 4, di);                     /* C200.q */
                for (int l = 0; l < 4; l++) s.vi[si[l]] = ops[i][l];
                s.vfpuCtrl[0] = prefixes[p];
                s.vfpuCtrl[3] = 0x15u;
                before = s;
                const int kind = sr_vfpu_interp(&s, words[f]);
                for (int l = 0; l < 4; l++) before.vi[di[l]] = want[f][p][i][l];
                before.vfpuCtrl[0] = 0xe4u;
                g_checks++;
                if (kind != SR_VFPU_COMPUTE || memcmp(s.vi, before.vi, sizeof(s.vi)) != 0 ||
                    memcmp(s.vfpuCtrl, before.vfpuCtrl, sizeof(s.vfpuCtrl)) != 0) {
                    g_failures++;
                    bad = 1;
                    fprintf(stderr, "FAIL: PSP-VFPU-SORT-001 vsrt%d.q set %d prefix 0x%05x: psp=%08x "
                            "%08x %08x %08x interp=%08x %08x %08x %08x kind=%d\n", f + 1, i,
                            prefixes[p], want[f][p][i][0], want[f][p][i][1], want[f][p][i][2],
                            want[f][p][i][3], s.vi[di[0]], s.vi[di[1]], s.vi[di[2]], s.vi[di[3]],
                            kind);
                }
            }
        }
    }
    /* The other sizes are unmeasured: refused. */
    static const struct { uint32_t w, ctrl0, ctrl1, ctrl2; } refuse[] = {
        {0xd0400088u, 0xe4u, 0xe4u, 0u},      /* vsrt1.p */
        {0xd0498008u, 0xe4u, 0xe4u, 0u},      /* vsrt4.t */
    };
    for (unsigned r = 0; r < sizeof(refuse) / sizeof(refuse[0]); r++) {
        CpuState s, before;
        setup_identity_compute(&s);
        s.vfpuCtrl[0] = refuse[r].ctrl0;
        s.vfpuCtrl[1] = refuse[r].ctrl1;
        s.vfpuCtrl[2] = refuse[r].ctrl2;
        before = s;
        const int kind = sr_vfpu_interp(&s, refuse[r].w);
        g_checks++;
        if (kind != SR_VFPU_OTHER || memcmp(&s, &before, sizeof(s)) != 0) {
            g_failures++;
            bad = 1;
            fprintf(stderr, "FAIL: PSP-VFPU-SORT-001 unmeasured form %u word 0x%08x accepted\n",
                    r, refuse[r].w);
        }
    }
    return bad;
}

/* PSP-VFPU-FORMS2-001 (PSP-3000, 2026-10-29, issue #326): pass 0 of the hardware log,
 * replayed through sr_vfpu_interp. vrnds.s from two random-unit states per seed; vrndi,
 * vrndf1 and vrndf2 at .p/.t/.q from eight states; vf2h.p/.q and vc2i.s under no S prefix,
 * negate-all and wzyx with lanes 0 and 2 negated. Sources are C000, results C000 (draws)
 * or C200 / S200. vc2i under the swizzle prefix, and every form under a prefix the probe
 * did not measure, must refuse with no state change. */
static int check_psp_measured_forms2(void) {
    static const struct { uint32_t seed, pre[8], want[8]; } seeds[48] = {
        {0x00000000u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {0x00000000u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {0x00000001u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f810001u, 0x3f800001u, 0x3f800001u, 0x3f800001u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {0x00000001u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f810001u, 0x3f800001u, 0x3f800001u, 0x3f800001u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {0x80000000u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f808000u, 0x3f808000u, 0x3f808000u, 0x3f888000u}},
        {0x80000000u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f808000u, 0x3f808000u, 0x3f808000u, 0x3f888000u}},
        {0xffffffffu, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu}},
        {0xffffffffu, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu}},
        {0x3f800000u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f803f80u, 0x3f883f80u, 0x3f8f3f80u, 0x3f833f80u}},
        {0x3f800000u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f803f80u, 0x3f883f80u, 0x3f8f3f80u, 0x3f833f80u}},
        {0x7fc00000u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f807fc0u, 0x3f8c7fc0u, 0x3f8f7fc0u, 0x3f877fc0u}},
        {0x7fc00000u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f807fc0u, 0x3f8c7fc0u, 0x3f8f7fc0u, 0x3f877fc0u}},
        {0x12345678u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f885678u, 0x3f875678u, 0x3f865678u, 0x3f855678u, 0x3f841234u, 0x3f831234u, 0x3f821234u, 0x3f811234u}},
        {0x12345678u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f885678u, 0x3f875678u, 0x3f865678u, 0x3f855678u, 0x3f841234u, 0x3f831234u, 0x3f821234u, 0x3f811234u}},
        {0xdeadbeefu, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f8fbeefu, 0x3f8ebeefu, 0x3f8ebeefu, 0x3f8bbeefu, 0x3f8ddeadu, 0x3f8adeadu, 0x3f8edeadu, 0x3f8ddeadu}},
        {0xdeadbeefu, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f8fbeefu, 0x3f8ebeefu, 0x3f8ebeefu, 0x3f8bbeefu, 0x3f8ddeadu, 0x3f8adeadu, 0x3f8edeadu, 0x3f8ddeadu}},
        {0x00000002u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f820002u, 0x3f800002u, 0x3f800002u, 0x3f800002u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {0x00000002u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f820002u, 0x3f800002u, 0x3f800002u, 0x3f800002u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {0x00000100u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f800100u, 0x3f800100u, 0x3f810100u, 0x3f800100u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {0x00000100u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f800100u, 0x3f800100u, 0x3f810100u, 0x3f800100u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {0x00010000u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f810001u, 0x3f800001u, 0x3f800001u, 0x3f800001u}},
        {0x00010000u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f810001u, 0x3f800001u, 0x3f800001u, 0x3f800001u}},
        {0x01000000u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800100u, 0x3f800100u, 0x3f810100u, 0x3f800100u}},
        {0x01000000u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800100u, 0x3f800100u, 0x3f810100u, 0x3f800100u}},
        {0x40000000u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f804000u, 0x3f804000u, 0x3f804000u, 0x3f844000u}},
        {0x40000000u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f804000u, 0x3f804000u, 0x3f804000u, 0x3f844000u}},
        {0x7fffffffu, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8f7fffu, 0x3f8f7fffu, 0x3f8f7fffu, 0x3f877fffu}},
        {0x7fffffffu, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8f7fffu, 0x3f8f7fffu, 0x3f8f7fffu, 0x3f877fffu}},
        {0x55555555u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f855555u, 0x3f855555u, 0x3f855555u, 0x3f855555u, 0x3f855555u, 0x3f855555u, 0x3f855555u, 0x3f855555u}},
        {0x55555555u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f855555u, 0x3f855555u, 0x3f855555u, 0x3f855555u, 0x3f855555u, 0x3f855555u, 0x3f855555u, 0x3f855555u}},
        {0xaaaaaaaau, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f8aaaaau, 0x3f8aaaaau, 0x3f8aaaaau, 0x3f8aaaaau, 0x3f8aaaaau, 0x3f8aaaaau, 0x3f8aaaaau, 0x3f8aaaaau}},
        {0xaaaaaaaau, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f8aaaaau, 0x3f8aaaaau, 0x3f8aaaaau, 0x3f8aaaaau, 0x3f8aaaaau, 0x3f8aaaaau, 0x3f8aaaaau, 0x3f8aaaaau}},
        {0x0000ffffu, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {0x0000ffffu, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {0xffff0000u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu}},
        {0xffff0000u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu}},
        {0x2468ace0u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f80ace0u, 0x3f8eace0u, 0x3f8cace0u, 0x3f8aace0u, 0x3f882468u, 0x3f862468u, 0x3f842468u, 0x3f822468u}},
        {0x2468ace0u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f80ace0u, 0x3f8eace0u, 0x3f8cace0u, 0x3f8aace0u, 0x3f882468u, 0x3f862468u, 0x3f842468u, 0x3f822468u}},
        {0x13579bdfu, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f8f9bdfu, 0x3f8d9bdfu, 0x3f8b9bdfu, 0x3f899bdfu, 0x3f871357u, 0x3f851357u, 0x3f831357u, 0x3f811357u}},
        {0x13579bdfu, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f8f9bdfu, 0x3f8d9bdfu, 0x3f8b9bdfu, 0x3f899bdfu, 0x3f871357u, 0x3f851357u, 0x3f831357u, 0x3f811357u}},
        {0x907f6e50u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f806e50u, 0x3f856e50u, 0x3f8e6e50u, 0x3f866e50u, 0x3f8f907fu, 0x3f87907fu, 0x3f80907fu, 0x3f89907fu}},
        {0x907f6e50u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f806e50u, 0x3f856e50u, 0x3f8e6e50u, 0x3f866e50u, 0x3f8f907fu, 0x3f87907fu, 0x3f80907fu, 0x3f89907fu}},
        {0xc4d5e6d8u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f88e6d8u, 0x3f8de6d8u, 0x3f86e6d8u, 0x3f8ee6d8u, 0x3f85c4d5u, 0x3f8dc4d5u, 0x3f84c4d5u, 0x3f8cc4d5u}},
        {0xc4d5e6d8u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f88e6d8u, 0x3f8de6d8u, 0x3f86e6d8u, 0x3f8ee6d8u, 0x3f85c4d5u, 0x3f8dc4d5u, 0x3f84c4d5u, 0x3f8cc4d5u}},
        {0x3f800001u, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f810001u, 0x3f800001u, 0x3f800001u, 0x3f800001u, 0x3f803f80u, 0x3f883f80u, 0x3f8f3f80u, 0x3f833f80u}},
        {0x3f800001u, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f810001u, 0x3f800001u, 0x3f800001u, 0x3f800001u, 0x3f803f80u, 0x3f883f80u, 0x3f8f3f80u, 0x3f833f80u}},
        {0x00000fffu, {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f8f0fffu, 0x3f8f0fffu, 0x3f8f0fffu, 0x3f800fffu, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {0x00000fffu, {0x3f88ace0u, 0x3f879bdfu, 0x3f866e50u, 0x3f85e6d8u, 0x3f842468u, 0x3f831357u, 0x3f82907fu, 0x3f81c4d5u}, {0x3f8f0fffu, 0x3f8f0fffu, 0x3f8f0fffu, 0x3f800fffu, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
    };
    static const struct { uint32_t word, pre[8], lanes[4], rcx[8]; } draws[72] = {
        {0xd0210080u, {0x3f80ace0u, 0x3f809bdfu, 0x3f800000u, 0x3f800000u, 0x3f802468u, 0x3f801357u, 0x3f800000u, 0x3f800000u}, {0x377292dfu, 0x0b27424au, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f80fdaeu, 0x3f809531u, 0x3f800000u, 0x3f800000u, 0x3f800173u, 0x3f8035feu, 0x3f800000u, 0x3f800000u}},
        {0xd0210080u, {0x3f81bdf1u, 0x3f809bdfu, 0x3f800001u, 0x3f800000u, 0x3f803579u, 0x3f801347u, 0x3f800000u, 0x3f808000u}, {0x46d5268cu, 0xa6d0cae1u, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f808f67u, 0x3f809721u, 0x3f800002u, 0x3f800004u, 0x3f8054e5u, 0x3f8071efu, 0x3f800000u, 0x3f808000u}},
        {0xd0210080u, {0x3f82cf02u, 0x3f809bdfu, 0x3f80ffffu, 0x3f80e6d8u, 0x3f80468au, 0x3f801377u, 0x3f807fffu, 0x3f80c4d5u}, {0x3e61348au, 0x43e61d45u, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f802120u, 0x3f809130u, 0x3f80cdb1u, 0x3f80823au, 0x3f80a857u, 0x3f80bddcu, 0x3f8009abu, 0x3f80d82du}},
        {0xd0210080u, {0x3f83e013u, 0x3f809bdfu, 0x3f800000u, 0x3f800001u, 0x3f80579bu, 0x3f801367u, 0x3f808000u, 0x3f800000u}, {0xf5964604u, 0x55e3d82eu, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f80b2d9u, 0x3f809320u, 0x3f800005u, 0x3f80000bu, 0x3f80fbc8u, 0x3f80f9cdu, 0x3f808000u, 0x3f800000u}},
        {0xd0210080u, {0x3f8ff124u, 0x3f809bdfu, 0x3f80fffeu, 0x3f800000u, 0x3f8068acu, 0x3f801317u, 0x3f80ffffu, 0x3f80c000u}, {0x34f4e1e0u, 0xf9cd64abu, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f814492u, 0x3f809d33u, 0x3f80000du, 0x3f80001bu, 0x3f804f3au, 0x3f8025bau, 0x3f808000u, 0x3f80c000u}},
        {0xd0210080u, {0x3f800235u, 0x3f819bdfu, 0x3f80ffffu, 0x3f80cdefu, 0x3f8079beu, 0x3f801307u, 0x3f80ffffu, 0x3f8089abu}, {0xb4b27b38u, 0x28ce8920u, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f80d64bu, 0x3f809f23u, 0x3f809bedu, 0x3f8005cau, 0x3f80a2abu, 0x3f8061abu, 0x3f801357u, 0x3f80b05bu}},
        {0xd0210080u, {0x3f8f1346u, 0x3f8f9bdfu, 0x3f8f6e50u, 0x3f8fffffu, 0x3f808acfu, 0x3f801337u, 0x3f80907fu, 0x3f807fffu}, {0x44b6ddcfu, 0x3960e035u, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f806804u, 0x3f809932u, 0x3f806e4du, 0x3f80dc99u, 0x3f80f61du, 0x3f80ad98u, 0x3f809080u, 0x3f80a100u}},
        {0xd0210080u, {0x3f882457u, 0x3f879bdfu, 0x3f865a5au, 0x3f85ffffu, 0x3f849be0u, 0x3f831327u, 0x3f825a5au, 0x3f81ffffu}, {0x0c35f67eu, 0xb118ab4du, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f81f9bdu, 0x3f809b22u, 0x3f80b0d0u, 0x3f80619fu, 0x3f80498eu, 0x3f80e989u, 0x3f806c8eu, 0x3f80d91du}},
        {0xd0218000u, {0x3f80ace0u, 0x3f809bdfu, 0x3f800000u, 0x3f800000u, 0x3f802468u, 0x3f801357u, 0x3f800000u, 0x3f800000u}, {0x17b20f94u, 0x377292dfu, 0x0b27424au, 0x7a5a5a5au}, {0x3f80fa57u, 0x3f80153du, 0x3f800000u, 0x3f800000u, 0x3f800b71u, 0x3f800c40u, 0x3f800000u, 0x3f800000u}},
        {0xd0218000u, {0x3f81bdf1u, 0x3f809bdfu, 0x3f800001u, 0x3f800000u, 0x3f803579u, 0x3f801347u, 0x3f800000u, 0x3f808000u}, {0x15f832aau, 0x46d5268cu, 0xa6d0cae1u, 0x7a5a5a5au}, {0x3f80107cu, 0x3f802224u, 0x3f800004u, 0x3f80000au, 0x3f803383u, 0x3f80e275u, 0x3f808000u, 0x3f800000u}},
        {0xd0218000u, {0x3f82cf02u, 0x3f809bdfu, 0x3f80ffffu, 0x3f80e6d8u, 0x3f80468au, 0x3f801377u, 0x3f807fffu, 0x3f80c4d5u}, {0xe6455833u, 0x3e61348au, 0x43e61d45u, 0x7a5a5a5au}, {0x3f8026a1u, 0x3f805f6du, 0x3f80823au, 0x3f80d225u, 0x3f805b94u, 0x3f80d0aau, 0x3f80d82du, 0x3f80ba06u}},
        {0xd0218000u, {0x3f83e013u, 0x3f809bdfu, 0x3f800000u, 0x3f800001u, 0x3f80579bu, 0x3f801367u, 0x3f808000u, 0x3f800000u}, {0x4244a555u, 0xf5964604u, 0x55e3d82eu, 0x7a5a5a5au}, {0x3f803cc6u, 0x3f806874u, 0x3f80000bu, 0x3f80001bu, 0x3f8083a5u, 0x3f803e9fu, 0x3f800000u, 0x3f808000u}},
        {0xd0218000u, {0x3f8ff124u, 0x3f809bdfu, 0x3f80fffeu, 0x3f800000u, 0x3f8068acu, 0x3f801317u, 0x3f80ffffu, 0x3f80c000u}, {0x613a54ccu, 0x34f4e1e0u, 0xf9cd64abu, 0x7a5a5a5au}, {0x3f8052ebu, 0x3f80019du, 0x3f80001bu, 0x3f800044u, 0x3f80abb6u, 0x3f80b584u, 0x3f80c000u, 0x3f800000u}},
        {0xd0218000u, {0x3f800235u, 0x3f819bdfu, 0x3f80ffffu, 0x3f80cdefu, 0x3f8079beu, 0x3f801307u, 0x3f80ffffu, 0x3f8089abu}, {0xa3864715u, 0xb4b27b38u, 0x28ce8920u, 0x7a5a5a5au}, {0x3f806910u, 0x3f803684u, 0x3f8005cau, 0x3f80a781u, 0x3f80d3c7u, 0x3f805bb1u, 0x3f80b05bu, 0x3f80740du}},
        {0xd0218000u, {0x3f8f1346u, 0x3f8f9bdfu, 0x3f8f6e50u, 0x3f8fffffu, 0x3f808acfu, 0x3f801337u, 0x3f80907fu, 0x3f807fffu}, {0x37c8f281u, 0x44b6ddcfu, 0x3960e035u, 0x7a5a5a5au}, {0x3f807f35u, 0x3f804bcdu, 0x3f80dc99u, 0x3f80277fu, 0x3f80fbd8u, 0x3f80696eu, 0x3f80a100u, 0x3f80d282u}},
        {0xd0218000u, {0x3f882457u, 0x3f879bdfu, 0x3f865a5au, 0x3f85ffffu, 0x3f849be0u, 0x3f831327u, 0x3f825a5au, 0x3f81ffffu}, {0xca0e863du, 0x0c35f67eu, 0xb118ab4du, 0x7a5a5a5au}, {0x3f80955au, 0x3f807cd4u, 0x3f80619fu, 0x3f80740fu, 0x3f8023e9u, 0x3f80875bu, 0x3f80d91du, 0x3f801ec9u}},
        {0xd0218080u, {0x3f80ace0u, 0x3f809bdfu, 0x3f800000u, 0x3f800000u, 0x3f802468u, 0x3f801357u, 0x3f800000u, 0x3f800000u}, {0xc064de3au, 0x17b20f94u, 0x377292dfu, 0x0b27424au}, {0x3f80e2acu, 0x3f80fb8eu, 0x3f800000u, 0x3f800000u, 0x3f80ee52u, 0x3f80d211u, 0x3f800000u, 0x3f800000u}},
        {0xd0218080u, {0x3f81bdf1u, 0x3f809bdfu, 0x3f800001u, 0x3f800000u, 0x3f803579u, 0x3f801347u, 0x3f800000u, 0x3f808000u}, {0xf8482621u, 0x15f832aau, 0x46d5268cu, 0xa6d0cae1u}, {0x3f807f4du, 0x3f80a6bcu, 0x3f80000au, 0x3f800018u, 0x3f80f846u, 0x3f808001u, 0x3f800000u, 0x3f808000u}},
        {0xd0218080u, {0x3f82cf02u, 0x3f809bdfu, 0x3f80ffffu, 0x3f80e6d8u, 0x3f80468au, 0x3f801377u, 0x3f807fffu, 0x3f80c4d5u}, {0x42272d80u, 0xe6455833u, 0x3e61348au, 0x43e61d45u}, {0x3f811beeu, 0x3f80eb0eu, 0x3f80d225u, 0x3f802684u, 0x3f80023au, 0x3f80f3b1u, 0x3f80ba06u, 0x3f804c3bu}},
        {0xd0218080u, {0x3f83e013u, 0x3f809bdfu, 0x3f800000u, 0x3f800001u, 0x3f80579bu, 0x3f801367u, 0x3f808000u, 0x3f800000u}, {0xadcf6f0cu, 0x4244a555u, 0xf5964604u, 0x55e3d82eu}, {0x3f80b88fu, 0x3f80b63cu, 0x3f80001bu, 0x3f800041u, 0x3f800c2du, 0x3f80a1a1u, 0x3f808000u, 0x3f800000u}},
        {0xd0218080u, {0x3f8ff124u, 0x3f809bdfu, 0x3f80fffeu, 0x3f800000u, 0x3f8068acu, 0x3f801317u, 0x3f80ffffu, 0x3f80c000u}, {0x59622959u, 0x613a54ccu, 0x34f4e1e0u, 0xf9cd64abu}, {0x3f805530u, 0x3f80d386u, 0x3f800044u, 0x3f8000a3u, 0x3f801621u, 0x3f808340u, 0x3f800000u, 0x3f80c000u}},
        {0xd0218080u, {0x3f800235u, 0x3f819bdfu, 0x3f80ffffu, 0x3f80cdefu, 0x3f8079beu, 0x3f801307u, 0x3f80ffffu, 0x3f8089abu}, {0x89dbd551u, 0xa3864715u, 0xb4b27b38u, 0x28ce8920u}, {0x3f80f1d1u, 0x3f808eb4u, 0x3f80a781u, 0x3f8054ccu, 0x3f802014u, 0x3f80d150u, 0x3f80740du, 0x3f809876u}},
        {0xd0218080u, {0x3f8f1346u, 0x3f8f9bdfu, 0x3f8f6e50u, 0x3f8fffffu, 0x3f808acfu, 0x3f801337u, 0x3f80907fu, 0x3f807fffu}, {0x12ee7d0fu, 0x37c8f281u, 0x44b6ddcfu, 0x3960e035u}, {0x3f818e72u, 0x3f80c306u, 0x3f80277fu, 0x3f802b97u, 0x3f802a08u, 0x3f80a2e0u, 0x3f80d282u, 0x3f804605u}},
        {0xd0218080u, {0x3f882457u, 0x3f879bdfu, 0x3f865a5au, 0x3f85ffffu, 0x3f849be0u, 0x3f831327u, 0x3f825a5au, 0x3f81ffffu}, {0x3b9d1304u, 0xca0e863du, 0x0c35f67eu, 0xb118ab4du}, {0x3f802b13u, 0x3f809e34u, 0x3f80740fu, 0x3f8049bdu, 0x3f8033fcu, 0x3f80f0f0u, 0x3f801ec9u, 0x3f8016b0u}},
        {0xd0220080u, {0x3f80ace0u, 0x3f809bdfu, 0x3f800000u, 0x3f800000u, 0x3f802468u, 0x3f801357u, 0x3f800000u, 0x3f800000u}, {0x3ff292dfu, 0x3fa7424au, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f80fdaeu, 0x3f809531u, 0x3f800000u, 0x3f800000u, 0x3f800173u, 0x3f8035feu, 0x3f800000u, 0x3f800000u}},
        {0xd0220080u, {0x3f81bdf1u, 0x3f809bdfu, 0x3f800001u, 0x3f800000u, 0x3f803579u, 0x3f801347u, 0x3f800000u, 0x3f808000u}, {0x3fd5268cu, 0x3fd0cae1u, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f808f67u, 0x3f809721u, 0x3f800002u, 0x3f800004u, 0x3f8054e5u, 0x3f8071efu, 0x3f800000u, 0x3f808000u}},
        {0xd0220080u, {0x3f82cf02u, 0x3f809bdfu, 0x3f80ffffu, 0x3f80e6d8u, 0x3f80468au, 0x3f801377u, 0x3f807fffu, 0x3f80c4d5u}, {0x3fe1348au, 0x3fe61d45u, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f802120u, 0x3f809130u, 0x3f80cdb1u, 0x3f80823au, 0x3f80a857u, 0x3f80bddcu, 0x3f8009abu, 0x3f80d82du}},
        {0xd0220080u, {0x3f83e013u, 0x3f809bdfu, 0x3f800000u, 0x3f800001u, 0x3f80579bu, 0x3f801367u, 0x3f808000u, 0x3f800000u}, {0x3f964604u, 0x3fe3d82eu, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f80b2d9u, 0x3f809320u, 0x3f800005u, 0x3f80000bu, 0x3f80fbc8u, 0x3f80f9cdu, 0x3f808000u, 0x3f800000u}},
        {0xd0220080u, {0x3f8ff124u, 0x3f809bdfu, 0x3f80fffeu, 0x3f800000u, 0x3f8068acu, 0x3f801317u, 0x3f80ffffu, 0x3f80c000u}, {0x3ff4e1e0u, 0x3fcd64abu, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f814492u, 0x3f809d33u, 0x3f80000du, 0x3f80001bu, 0x3f804f3au, 0x3f8025bau, 0x3f808000u, 0x3f80c000u}},
        {0xd0220080u, {0x3f800235u, 0x3f819bdfu, 0x3f80ffffu, 0x3f80cdefu, 0x3f8079beu, 0x3f801307u, 0x3f80ffffu, 0x3f8089abu}, {0x3fb27b38u, 0x3fce8920u, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f80d64bu, 0x3f809f23u, 0x3f809bedu, 0x3f8005cau, 0x3f80a2abu, 0x3f8061abu, 0x3f801357u, 0x3f80b05bu}},
        {0xd0220080u, {0x3f8f1346u, 0x3f8f9bdfu, 0x3f8f6e50u, 0x3f8fffffu, 0x3f808acfu, 0x3f801337u, 0x3f80907fu, 0x3f807fffu}, {0x3fb6ddcfu, 0x3fe0e035u, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f806804u, 0x3f809932u, 0x3f806e4du, 0x3f80dc99u, 0x3f80f61du, 0x3f80ad98u, 0x3f809080u, 0x3f80a100u}},
        {0xd0220080u, {0x3f882457u, 0x3f879bdfu, 0x3f865a5au, 0x3f85ffffu, 0x3f849be0u, 0x3f831327u, 0x3f825a5au, 0x3f81ffffu}, {0x3fb5f67eu, 0x3f98ab4du, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f81f9bdu, 0x3f809b22u, 0x3f80b0d0u, 0x3f80619fu, 0x3f80498eu, 0x3f80e989u, 0x3f806c8eu, 0x3f80d91du}},
        {0xd0228000u, {0x3f80ace0u, 0x3f809bdfu, 0x3f800000u, 0x3f800000u, 0x3f802468u, 0x3f801357u, 0x3f800000u, 0x3f800000u}, {0x3fb20f94u, 0x3ff292dfu, 0x3fa7424au, 0x7a5a5a5au}, {0x3f80fa57u, 0x3f80153du, 0x3f800000u, 0x3f800000u, 0x3f800b71u, 0x3f800c40u, 0x3f800000u, 0x3f800000u}},
        {0xd0228000u, {0x3f81bdf1u, 0x3f809bdfu, 0x3f800001u, 0x3f800000u, 0x3f803579u, 0x3f801347u, 0x3f800000u, 0x3f808000u}, {0x3ff832aau, 0x3fd5268cu, 0x3fd0cae1u, 0x7a5a5a5au}, {0x3f80107cu, 0x3f802224u, 0x3f800004u, 0x3f80000au, 0x3f803383u, 0x3f80e275u, 0x3f808000u, 0x3f800000u}},
        {0xd0228000u, {0x3f82cf02u, 0x3f809bdfu, 0x3f80ffffu, 0x3f80e6d8u, 0x3f80468au, 0x3f801377u, 0x3f807fffu, 0x3f80c4d5u}, {0x3fc55833u, 0x3fe1348au, 0x3fe61d45u, 0x7a5a5a5au}, {0x3f8026a1u, 0x3f805f6du, 0x3f80823au, 0x3f80d225u, 0x3f805b94u, 0x3f80d0aau, 0x3f80d82du, 0x3f80ba06u}},
        {0xd0228000u, {0x3f83e013u, 0x3f809bdfu, 0x3f800000u, 0x3f800001u, 0x3f80579bu, 0x3f801367u, 0x3f808000u, 0x3f800000u}, {0x3fc4a555u, 0x3f964604u, 0x3fe3d82eu, 0x7a5a5a5au}, {0x3f803cc6u, 0x3f806874u, 0x3f80000bu, 0x3f80001bu, 0x3f8083a5u, 0x3f803e9fu, 0x3f800000u, 0x3f808000u}},
        {0xd0228000u, {0x3f8ff124u, 0x3f809bdfu, 0x3f80fffeu, 0x3f800000u, 0x3f8068acu, 0x3f801317u, 0x3f80ffffu, 0x3f80c000u}, {0x3fba54ccu, 0x3ff4e1e0u, 0x3fcd64abu, 0x7a5a5a5au}, {0x3f8052ebu, 0x3f80019du, 0x3f80001bu, 0x3f800044u, 0x3f80abb6u, 0x3f80b584u, 0x3f80c000u, 0x3f800000u}},
        {0xd0228000u, {0x3f800235u, 0x3f819bdfu, 0x3f80ffffu, 0x3f80cdefu, 0x3f8079beu, 0x3f801307u, 0x3f80ffffu, 0x3f8089abu}, {0x3f864715u, 0x3fb27b38u, 0x3fce8920u, 0x7a5a5a5au}, {0x3f806910u, 0x3f803684u, 0x3f8005cau, 0x3f80a781u, 0x3f80d3c7u, 0x3f805bb1u, 0x3f80b05bu, 0x3f80740du}},
        {0xd0228000u, {0x3f8f1346u, 0x3f8f9bdfu, 0x3f8f6e50u, 0x3f8fffffu, 0x3f808acfu, 0x3f801337u, 0x3f80907fu, 0x3f807fffu}, {0x3fc8f281u, 0x3fb6ddcfu, 0x3fe0e035u, 0x7a5a5a5au}, {0x3f807f35u, 0x3f804bcdu, 0x3f80dc99u, 0x3f80277fu, 0x3f80fbd8u, 0x3f80696eu, 0x3f80a100u, 0x3f80d282u}},
        {0xd0228000u, {0x3f882457u, 0x3f879bdfu, 0x3f865a5au, 0x3f85ffffu, 0x3f849be0u, 0x3f831327u, 0x3f825a5au, 0x3f81ffffu}, {0x3f8e863du, 0x3fb5f67eu, 0x3f98ab4du, 0x7a5a5a5au}, {0x3f80955au, 0x3f807cd4u, 0x3f80619fu, 0x3f80740fu, 0x3f8023e9u, 0x3f80875bu, 0x3f80d91du, 0x3f801ec9u}},
        {0xd0228080u, {0x3f80ace0u, 0x3f809bdfu, 0x3f800000u, 0x3f800000u, 0x3f802468u, 0x3f801357u, 0x3f800000u, 0x3f800000u}, {0x3fe4de3au, 0x3fb20f94u, 0x3ff292dfu, 0x3fa7424au}, {0x3f80e2acu, 0x3f80fb8eu, 0x3f800000u, 0x3f800000u, 0x3f80ee52u, 0x3f80d211u, 0x3f800000u, 0x3f800000u}},
        {0xd0228080u, {0x3f81bdf1u, 0x3f809bdfu, 0x3f800001u, 0x3f800000u, 0x3f803579u, 0x3f801347u, 0x3f800000u, 0x3f808000u}, {0x3fc82621u, 0x3ff832aau, 0x3fd5268cu, 0x3fd0cae1u}, {0x3f807f4du, 0x3f80a6bcu, 0x3f80000au, 0x3f800018u, 0x3f80f846u, 0x3f808001u, 0x3f800000u, 0x3f808000u}},
        {0xd0228080u, {0x3f82cf02u, 0x3f809bdfu, 0x3f80ffffu, 0x3f80e6d8u, 0x3f80468au, 0x3f801377u, 0x3f807fffu, 0x3f80c4d5u}, {0x3fa72d80u, 0x3fc55833u, 0x3fe1348au, 0x3fe61d45u}, {0x3f811beeu, 0x3f80eb0eu, 0x3f80d225u, 0x3f802684u, 0x3f80023au, 0x3f80f3b1u, 0x3f80ba06u, 0x3f804c3bu}},
        {0xd0228080u, {0x3f83e013u, 0x3f809bdfu, 0x3f800000u, 0x3f800001u, 0x3f80579bu, 0x3f801367u, 0x3f808000u, 0x3f800000u}, {0x3fcf6f0cu, 0x3fc4a555u, 0x3f964604u, 0x3fe3d82eu}, {0x3f80b88fu, 0x3f80b63cu, 0x3f80001bu, 0x3f800041u, 0x3f800c2du, 0x3f80a1a1u, 0x3f808000u, 0x3f800000u}},
        {0xd0228080u, {0x3f8ff124u, 0x3f809bdfu, 0x3f80fffeu, 0x3f800000u, 0x3f8068acu, 0x3f801317u, 0x3f80ffffu, 0x3f80c000u}, {0x3fe22959u, 0x3fba54ccu, 0x3ff4e1e0u, 0x3fcd64abu}, {0x3f805530u, 0x3f80d386u, 0x3f800044u, 0x3f8000a3u, 0x3f801621u, 0x3f808340u, 0x3f800000u, 0x3f80c000u}},
        {0xd0228080u, {0x3f800235u, 0x3f819bdfu, 0x3f80ffffu, 0x3f80cdefu, 0x3f8079beu, 0x3f801307u, 0x3f80ffffu, 0x3f8089abu}, {0x3fdbd551u, 0x3f864715u, 0x3fb27b38u, 0x3fce8920u}, {0x3f80f1d1u, 0x3f808eb4u, 0x3f80a781u, 0x3f8054ccu, 0x3f802014u, 0x3f80d150u, 0x3f80740du, 0x3f809876u}},
        {0xd0228080u, {0x3f8f1346u, 0x3f8f9bdfu, 0x3f8f6e50u, 0x3f8fffffu, 0x3f808acfu, 0x3f801337u, 0x3f80907fu, 0x3f807fffu}, {0x3fee7d0fu, 0x3fc8f281u, 0x3fb6ddcfu, 0x3fe0e035u}, {0x3f818e72u, 0x3f80c306u, 0x3f80277fu, 0x3f802b97u, 0x3f802a08u, 0x3f80a2e0u, 0x3f80d282u, 0x3f804605u}},
        {0xd0228080u, {0x3f882457u, 0x3f879bdfu, 0x3f865a5au, 0x3f85ffffu, 0x3f849be0u, 0x3f831327u, 0x3f825a5au, 0x3f81ffffu}, {0x3f9d1304u, 0x3f8e863du, 0x3fb5f67eu, 0x3f98ab4du}, {0x3f802b13u, 0x3f809e34u, 0x3f80740fu, 0x3f8049bdu, 0x3f8033fcu, 0x3f80f0f0u, 0x3f801ec9u, 0x3f8016b0u}},
        {0xd0230080u, {0x3f80ace0u, 0x3f809bdfu, 0x3f800000u, 0x3f800000u, 0x3f802468u, 0x3f801357u, 0x3f800000u, 0x3f800000u}, {0x407292dfu, 0x4027424au, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f80fdaeu, 0x3f809531u, 0x3f800000u, 0x3f800000u, 0x3f800173u, 0x3f8035feu, 0x3f800000u, 0x3f800000u}},
        {0xd0230080u, {0x3f81bdf1u, 0x3f809bdfu, 0x3f800001u, 0x3f800000u, 0x3f803579u, 0x3f801347u, 0x3f800000u, 0x3f808000u}, {0x4055268cu, 0x4050cae1u, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f808f67u, 0x3f809721u, 0x3f800002u, 0x3f800004u, 0x3f8054e5u, 0x3f8071efu, 0x3f800000u, 0x3f808000u}},
        {0xd0230080u, {0x3f82cf02u, 0x3f809bdfu, 0x3f80ffffu, 0x3f80e6d8u, 0x3f80468au, 0x3f801377u, 0x3f807fffu, 0x3f80c4d5u}, {0x4061348au, 0x40661d45u, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f802120u, 0x3f809130u, 0x3f80cdb1u, 0x3f80823au, 0x3f80a857u, 0x3f80bddcu, 0x3f8009abu, 0x3f80d82du}},
        {0xd0230080u, {0x3f83e013u, 0x3f809bdfu, 0x3f800000u, 0x3f800001u, 0x3f80579bu, 0x3f801367u, 0x3f808000u, 0x3f800000u}, {0x40164604u, 0x4063d82eu, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f80b2d9u, 0x3f809320u, 0x3f800005u, 0x3f80000bu, 0x3f80fbc8u, 0x3f80f9cdu, 0x3f808000u, 0x3f800000u}},
        {0xd0230080u, {0x3f8ff124u, 0x3f809bdfu, 0x3f80fffeu, 0x3f800000u, 0x3f8068acu, 0x3f801317u, 0x3f80ffffu, 0x3f80c000u}, {0x4074e1e0u, 0x404d64abu, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f814492u, 0x3f809d33u, 0x3f80000du, 0x3f80001bu, 0x3f804f3au, 0x3f8025bau, 0x3f808000u, 0x3f80c000u}},
        {0xd0230080u, {0x3f800235u, 0x3f819bdfu, 0x3f80ffffu, 0x3f80cdefu, 0x3f8079beu, 0x3f801307u, 0x3f80ffffu, 0x3f8089abu}, {0x40327b38u, 0x404e8920u, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f80d64bu, 0x3f809f23u, 0x3f809bedu, 0x3f8005cau, 0x3f80a2abu, 0x3f8061abu, 0x3f801357u, 0x3f80b05bu}},
        {0xd0230080u, {0x3f8f1346u, 0x3f8f9bdfu, 0x3f8f6e50u, 0x3f8fffffu, 0x3f808acfu, 0x3f801337u, 0x3f80907fu, 0x3f807fffu}, {0x4036ddcfu, 0x4060e035u, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f806804u, 0x3f809932u, 0x3f806e4du, 0x3f80dc99u, 0x3f80f61du, 0x3f80ad98u, 0x3f809080u, 0x3f80a100u}},
        {0xd0230080u, {0x3f882457u, 0x3f879bdfu, 0x3f865a5au, 0x3f85ffffu, 0x3f849be0u, 0x3f831327u, 0x3f825a5au, 0x3f81ffffu}, {0x4035f67eu, 0x4018ab4du, 0x7a5a5a5au, 0x7a5a5a5au}, {0x3f81f9bdu, 0x3f809b22u, 0x3f80b0d0u, 0x3f80619fu, 0x3f80498eu, 0x3f80e989u, 0x3f806c8eu, 0x3f80d91du}},
        {0xd0238000u, {0x3f80ace0u, 0x3f809bdfu, 0x3f800000u, 0x3f800000u, 0x3f802468u, 0x3f801357u, 0x3f800000u, 0x3f800000u}, {0x40320f94u, 0x407292dfu, 0x4027424au, 0x7a5a5a5au}, {0x3f80fa57u, 0x3f80153du, 0x3f800000u, 0x3f800000u, 0x3f800b71u, 0x3f800c40u, 0x3f800000u, 0x3f800000u}},
        {0xd0238000u, {0x3f81bdf1u, 0x3f809bdfu, 0x3f800001u, 0x3f800000u, 0x3f803579u, 0x3f801347u, 0x3f800000u, 0x3f808000u}, {0x407832aau, 0x4055268cu, 0x4050cae1u, 0x7a5a5a5au}, {0x3f80107cu, 0x3f802224u, 0x3f800004u, 0x3f80000au, 0x3f803383u, 0x3f80e275u, 0x3f808000u, 0x3f800000u}},
        {0xd0238000u, {0x3f82cf02u, 0x3f809bdfu, 0x3f80ffffu, 0x3f80e6d8u, 0x3f80468au, 0x3f801377u, 0x3f807fffu, 0x3f80c4d5u}, {0x40455833u, 0x4061348au, 0x40661d45u, 0x7a5a5a5au}, {0x3f8026a1u, 0x3f805f6du, 0x3f80823au, 0x3f80d225u, 0x3f805b94u, 0x3f80d0aau, 0x3f80d82du, 0x3f80ba06u}},
        {0xd0238000u, {0x3f83e013u, 0x3f809bdfu, 0x3f800000u, 0x3f800001u, 0x3f80579bu, 0x3f801367u, 0x3f808000u, 0x3f800000u}, {0x4044a555u, 0x40164604u, 0x4063d82eu, 0x7a5a5a5au}, {0x3f803cc6u, 0x3f806874u, 0x3f80000bu, 0x3f80001bu, 0x3f8083a5u, 0x3f803e9fu, 0x3f800000u, 0x3f808000u}},
        {0xd0238000u, {0x3f8ff124u, 0x3f809bdfu, 0x3f80fffeu, 0x3f800000u, 0x3f8068acu, 0x3f801317u, 0x3f80ffffu, 0x3f80c000u}, {0x403a54ccu, 0x4074e1e0u, 0x404d64abu, 0x7a5a5a5au}, {0x3f8052ebu, 0x3f80019du, 0x3f80001bu, 0x3f800044u, 0x3f80abb6u, 0x3f80b584u, 0x3f80c000u, 0x3f800000u}},
        {0xd0238000u, {0x3f800235u, 0x3f819bdfu, 0x3f80ffffu, 0x3f80cdefu, 0x3f8079beu, 0x3f801307u, 0x3f80ffffu, 0x3f8089abu}, {0x40064715u, 0x40327b38u, 0x404e8920u, 0x7a5a5a5au}, {0x3f806910u, 0x3f803684u, 0x3f8005cau, 0x3f80a781u, 0x3f80d3c7u, 0x3f805bb1u, 0x3f80b05bu, 0x3f80740du}},
        {0xd0238000u, {0x3f8f1346u, 0x3f8f9bdfu, 0x3f8f6e50u, 0x3f8fffffu, 0x3f808acfu, 0x3f801337u, 0x3f80907fu, 0x3f807fffu}, {0x4048f281u, 0x4036ddcfu, 0x4060e035u, 0x7a5a5a5au}, {0x3f807f35u, 0x3f804bcdu, 0x3f80dc99u, 0x3f80277fu, 0x3f80fbd8u, 0x3f80696eu, 0x3f80a100u, 0x3f80d282u}},
        {0xd0238000u, {0x3f882457u, 0x3f879bdfu, 0x3f865a5au, 0x3f85ffffu, 0x3f849be0u, 0x3f831327u, 0x3f825a5au, 0x3f81ffffu}, {0x400e863du, 0x4035f67eu, 0x4018ab4du, 0x7a5a5a5au}, {0x3f80955au, 0x3f807cd4u, 0x3f80619fu, 0x3f80740fu, 0x3f8023e9u, 0x3f80875bu, 0x3f80d91du, 0x3f801ec9u}},
        {0xd0238080u, {0x3f80ace0u, 0x3f809bdfu, 0x3f800000u, 0x3f800000u, 0x3f802468u, 0x3f801357u, 0x3f800000u, 0x3f800000u}, {0x4064de3au, 0x40320f94u, 0x407292dfu, 0x4027424au}, {0x3f80e2acu, 0x3f80fb8eu, 0x3f800000u, 0x3f800000u, 0x3f80ee52u, 0x3f80d211u, 0x3f800000u, 0x3f800000u}},
        {0xd0238080u, {0x3f81bdf1u, 0x3f809bdfu, 0x3f800001u, 0x3f800000u, 0x3f803579u, 0x3f801347u, 0x3f800000u, 0x3f808000u}, {0x40482621u, 0x407832aau, 0x4055268cu, 0x4050cae1u}, {0x3f807f4du, 0x3f80a6bcu, 0x3f80000au, 0x3f800018u, 0x3f80f846u, 0x3f808001u, 0x3f800000u, 0x3f808000u}},
        {0xd0238080u, {0x3f82cf02u, 0x3f809bdfu, 0x3f80ffffu, 0x3f80e6d8u, 0x3f80468au, 0x3f801377u, 0x3f807fffu, 0x3f80c4d5u}, {0x40272d80u, 0x40455833u, 0x4061348au, 0x40661d45u}, {0x3f811beeu, 0x3f80eb0eu, 0x3f80d225u, 0x3f802684u, 0x3f80023au, 0x3f80f3b1u, 0x3f80ba06u, 0x3f804c3bu}},
        {0xd0238080u, {0x3f83e013u, 0x3f809bdfu, 0x3f800000u, 0x3f800001u, 0x3f80579bu, 0x3f801367u, 0x3f808000u, 0x3f800000u}, {0x404f6f0cu, 0x4044a555u, 0x40164604u, 0x4063d82eu}, {0x3f80b88fu, 0x3f80b63cu, 0x3f80001bu, 0x3f800041u, 0x3f800c2du, 0x3f80a1a1u, 0x3f808000u, 0x3f800000u}},
        {0xd0238080u, {0x3f8ff124u, 0x3f809bdfu, 0x3f80fffeu, 0x3f800000u, 0x3f8068acu, 0x3f801317u, 0x3f80ffffu, 0x3f80c000u}, {0x40622959u, 0x403a54ccu, 0x4074e1e0u, 0x404d64abu}, {0x3f805530u, 0x3f80d386u, 0x3f800044u, 0x3f8000a3u, 0x3f801621u, 0x3f808340u, 0x3f800000u, 0x3f80c000u}},
        {0xd0238080u, {0x3f800235u, 0x3f819bdfu, 0x3f80ffffu, 0x3f80cdefu, 0x3f8079beu, 0x3f801307u, 0x3f80ffffu, 0x3f8089abu}, {0x405bd551u, 0x40064715u, 0x40327b38u, 0x404e8920u}, {0x3f80f1d1u, 0x3f808eb4u, 0x3f80a781u, 0x3f8054ccu, 0x3f802014u, 0x3f80d150u, 0x3f80740du, 0x3f809876u}},
        {0xd0238080u, {0x3f8f1346u, 0x3f8f9bdfu, 0x3f8f6e50u, 0x3f8fffffu, 0x3f808acfu, 0x3f801337u, 0x3f80907fu, 0x3f807fffu}, {0x406e7d0fu, 0x4048f281u, 0x4036ddcfu, 0x4060e035u}, {0x3f818e72u, 0x3f80c306u, 0x3f80277fu, 0x3f802b97u, 0x3f802a08u, 0x3f80a2e0u, 0x3f80d282u, 0x3f804605u}},
        {0xd0238080u, {0x3f882457u, 0x3f879bdfu, 0x3f865a5au, 0x3f85ffffu, 0x3f849be0u, 0x3f831327u, 0x3f825a5au, 0x3f81ffffu}, {0x401d1304u, 0x400e863du, 0x4035f67eu, 0x4018ab4du}, {0x3f802b13u, 0x3f809e34u, 0x3f80740fu, 0x3f8049bdu, 0x3f8033fcu, 0x3f80f0f0u, 0x3f801ec9u, 0x3f8016b0u}},
    };
    static const struct { uint32_t word, pfx, src[4], want[2]; } halves[168] = {
        {0xd0320088u, 0x000000e4u, {0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u}, {0x80000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u}, {0x00008000u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x007fffffu, 0x38800000u, 0x387fffffu, 0x38800001u}, {0x04000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x007fffffu, 0x38800000u, 0x387fffffu, 0x38800001u}, {0x84008000u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x007fffffu, 0x38800000u, 0x387fffffu, 0x38800001u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0xb8800000u, 0x33800000u, 0x38000000u, 0x33c00000u}, {0x00008400u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0xb8800000u, 0x33800000u, 0x38000000u, 0x33c00000u}, {0x80000400u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0xb8800000u, 0x33800000u, 0x38000000u, 0x33c00000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x33000000u, 0x33000001u, 0x32ffffffu, 0x33c00001u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x33000000u, 0x33000001u, 0x32ffffffu, 0x33c00001u}, {0x80008000u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x33000000u, 0x33000001u, 0x32ffffffu, 0x33c00001u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x33bfffffu, 0x387fc000u, 0xb3800000u, 0xb3c00000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x33bfffffu, 0x387fc000u, 0xb3800000u, 0xb3c00000u}, {0x80008000u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x33bfffffu, 0x387fc000u, 0xb3800000u, 0xb3c00000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x3f801000u, 0x3f800fffu, 0x3f801001u, 0x3f803000u}, {0x3c003c00u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x3f801000u, 0x3f800fffu, 0x3f801001u, 0x3f803000u}, {0xbc00bc00u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x3f801000u, 0x3f800fffu, 0x3f801001u, 0x3f803000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x3f802fffu, 0x3f803001u, 0xbf801000u, 0xbf803000u}, {0x3c013c01u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x3f802fffu, 0x3f803001u, 0xbf801000u, 0xbf803000u}, {0xbc01bc01u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x3f802fffu, 0x3f803001u, 0xbf801000u, 0xbf803000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x477fe000u, 0x477fef00u, 0x477ff000u, 0x477fff00u}, {0x7bff7bffu, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x477fe000u, 0x477fef00u, 0x477ff000u, 0x477fff00u}, {0xfbfffbffu, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x477fe000u, 0x477fef00u, 0x477ff000u, 0x477fff00u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x47800000u, 0x49742400u, 0xc77fe000u, 0xc77ff000u}, {0x7c007c00u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x47800000u, 0x49742400u, 0xc77fe000u, 0xc77ff000u}, {0xfc00fc00u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x47800000u, 0x49742400u, 0xc77fe000u, 0xc77ff000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00000u}, {0xfc007c00u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00000u}, {0x7c00fc00u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x7f800001u, 0xff800001u, 0x7fc12345u, 0xffd54321u}, {0xfc017c01u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x7f800001u, 0xff800001u, 0x7fc12345u, 0xffd54321u}, {0x7c01fc01u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x7f800001u, 0xff800001u, 0x7fc12345u, 0xffd54321u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x7fa5a5a5u, 0xffbfffffu, 0x7fffffffu, 0xffffffffu}, {0xffff7da5u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x7fa5a5a5u, 0xffbfffffu, 0x7fffffffu, 0xffffffffu}, {0x7ffffda5u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x7fa5a5a5u, 0xffbfffffu, 0x7fffffffu, 0xffffffffu}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x3f800000u, 0xc0000000u, 0x3eaa7efau, 0x40490fd0u}, {0xc0003c00u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x3f800000u, 0xc0000000u, 0x3eaa7efau, 0x40490fd0u}, {0x4000bc00u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x3f800000u, 0xc0000000u, 0x3eaa7efau, 0x40490fd0u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x7fc00000u, 0x3f800000u, 0x477ff000u, 0xff800000u}, {0x3c007c00u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x7fc00000u, 0x3f800000u, 0x477ff000u, 0xff800000u}, {0xbc00fc00u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x7fc00000u, 0x3f800000u, 0x477ff000u, 0xff800000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x3f800000u, 0x7f800001u, 0x33800000u, 0x477fe000u}, {0x7c013c00u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x3f800000u, 0x7f800001u, 0x33800000u, 0x477fe000u}, {0xfc01bc00u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x3f800000u, 0x7f800001u, 0x33800000u, 0x477fe000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x7f800000u, 0x00000000u, 0x477fef00u, 0x33000001u}, {0x00007c00u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x7f800000u, 0x00000000u, 0x477fef00u, 0x33000001u}, {0x8000fc00u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x7f800000u, 0x00000000u, 0x477fef00u, 0x33000001u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0xff800000u, 0x80000000u, 0x80000001u, 0x3f801000u}, {0x8000fc00u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0xff800000u, 0x80000000u, 0x80000001u, 0x3f801000u}, {0x00007c00u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0xff800000u, 0x80000000u, 0x80000001u, 0x3f801000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x477fef00u, 0x477ff000u, 0x477fe000u, 0x477fff00u}, {0x7bff7bffu, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x477fef00u, 0x477ff000u, 0x477fe000u, 0x477fff00u}, {0xfbfffbffu, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x477fef00u, 0x477ff000u, 0x477fe000u, 0x477fff00u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x7f7fffffu, 0xff7fffffu, 0x00800000u, 0x80800000u}, {0xfc007c00u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x7f7fffffu, 0xff7fffffu, 0x00800000u, 0x80800000u}, {0x7c00fc00u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x7f7fffffu, 0xff7fffffu, 0x00800000u, 0x80800000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x38000001u, 0x37ffffffu, 0x33800001u, 0x337fffffu}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x38000001u, 0x37ffffffu, 0x33800001u, 0x337fffffu}, {0x80008000u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x38000001u, 0x37ffffffu, 0x33800001u, 0x337fffffu}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x33400000u, 0x34200000u, 0x34400000u, 0x34600000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x33400000u, 0x34200000u, 0x34400000u, 0x34600000u}, {0x80008000u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x33400000u, 0x34200000u, 0x34400000u, 0x34600000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x3eaaaaabu, 0xbeaaaaabu, 0x3dcccccdu, 0x42c80000u}, {0xb5553555u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x3eaaaaabu, 0xbeaaaaabu, 0x3dcccccdu, 0x42c80000u}, {0x3555b555u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x3eaaaaabu, 0xbeaaaaabu, 0x3dcccccdu, 0x42c80000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x40001000u, 0x40000fffu, 0x40001001u, 0x40003000u}, {0x40004000u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x40001000u, 0x40000fffu, 0x40001001u, 0x40003000u}, {0xc000c000u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x40001000u, 0x40000fffu, 0x40001001u, 0x40003000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x7fc00001u, 0xffc00001u, 0x7f800002u, 0xff800002u}, {0xfc017c01u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x7fc00001u, 0xffc00001u, 0x7f800002u, 0xff800002u}, {0x7c01fc01u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x7fc00001u, 0xffc00001u, 0x7f800002u, 0xff800002u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x80000000u, 0x00000000u, 0x7fc00000u, 0x3f800000u}, {0x00008000u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x80000000u, 0x00000000u, 0x7fc00000u, 0x3f800000u}, {0x80000000u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x80000000u, 0x00000000u, 0x7fc00000u, 0x3f800000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x477fffffu, 0x47800001u, 0x477ff001u, 0x477fefffu}, {0x7c007bffu, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x477fffffu, 0x47800001u, 0x477ff001u, 0x477fefffu}, {0xfc00fbffu, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x477fffffu, 0x47800001u, 0x477ff001u, 0x477fefffu}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0xc0600000u, 0x12345678u, 0x8abcdef0u, 0x3727c5acu}, {0x0000c300u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0xc0600000u, 0x12345678u, 0x8abcdef0u, 0x3727c5acu}, {0x80004300u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0xc0600000u, 0x12345678u, 0x8abcdef0u, 0x3727c5acu}, {0x00000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000000e4u, {0x00000002u, 0xb8800000u, 0x3f000000u, 0xff800000u}, {0x84000000u, 0x3fa10000u}},
        {0xd0320088u, 0x000f00e4u, {0x00000002u, 0xb8800000u, 0x3f000000u, 0xff800000u}, {0x04008000u, 0x3fa10000u}},
        {0xd0320088u, 0x0005001bu, {0x00000002u, 0xb8800000u, 0x3f000000u, 0xff800000u}, {0x00000000u, 0x3fa10000u}},
        {0xd0328088u, 0x000000e4u, {0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u}, {0x80000000u, 0x80000000u}},
        {0xd0328088u, 0x000f00e4u, {0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u}, {0x00008000u, 0x00008000u}},
        {0xd0328088u, 0x0005001bu, {0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u}, {0x00000000u, 0x00000000u}},
        {0xd0328088u, 0x000000e4u, {0x007fffffu, 0x38800000u, 0x387fffffu, 0x38800001u}, {0x04000000u, 0x04000000u}},
        {0xd0328088u, 0x000f00e4u, {0x007fffffu, 0x38800000u, 0x387fffffu, 0x38800001u}, {0x84008000u, 0x84008000u}},
        {0xd0328088u, 0x0005001bu, {0x007fffffu, 0x38800000u, 0x387fffffu, 0x38800001u}, {0x00008400u, 0x00008400u}},
        {0xd0328088u, 0x000000e4u, {0xb8800000u, 0x33800000u, 0x38000000u, 0x33c00000u}, {0x00008400u, 0x00000000u}},
        {0xd0328088u, 0x000f00e4u, {0xb8800000u, 0x33800000u, 0x38000000u, 0x33c00000u}, {0x80000400u, 0x80008000u}},
        {0xd0328088u, 0x0005001bu, {0xb8800000u, 0x33800000u, 0x38000000u, 0x33c00000u}, {0x00008000u, 0x84008000u}},
        {0xd0328088u, 0x000000e4u, {0x33000000u, 0x33000001u, 0x32ffffffu, 0x33c00001u}, {0x00000000u, 0x00000000u}},
        {0xd0328088u, 0x000f00e4u, {0x33000000u, 0x33000001u, 0x32ffffffu, 0x33c00001u}, {0x80008000u, 0x80008000u}},
        {0xd0328088u, 0x0005001bu, {0x33000000u, 0x33000001u, 0x32ffffffu, 0x33c00001u}, {0x00008000u, 0x00008000u}},
        {0xd0328088u, 0x000000e4u, {0x33bfffffu, 0x387fc000u, 0xb3800000u, 0xb3c00000u}, {0x00000000u, 0x80008000u}},
        {0xd0328088u, 0x000f00e4u, {0x33bfffffu, 0x387fc000u, 0xb3800000u, 0xb3c00000u}, {0x80008000u, 0x00000000u}},
        {0xd0328088u, 0x0005001bu, {0x33bfffffu, 0x387fc000u, 0xb3800000u, 0xb3c00000u}, {0x80000000u, 0x00008000u}},
        {0xd0328088u, 0x000000e4u, {0x3f801000u, 0x3f800fffu, 0x3f801001u, 0x3f803000u}, {0x3c003c00u, 0x3c013c00u}},
        {0xd0328088u, 0x000f00e4u, {0x3f801000u, 0x3f800fffu, 0x3f801001u, 0x3f803000u}, {0xbc00bc00u, 0xbc01bc00u}},
        {0xd0328088u, 0x0005001bu, {0x3f801000u, 0x3f800fffu, 0x3f801001u, 0x3f803000u}, {0x3c00bc01u, 0x3c00bc00u}},
        {0xd0328088u, 0x000000e4u, {0x3f802fffu, 0x3f803001u, 0xbf801000u, 0xbf803000u}, {0x3c013c01u, 0xbc01bc00u}},
        {0xd0328088u, 0x000f00e4u, {0x3f802fffu, 0x3f803001u, 0xbf801000u, 0xbf803000u}, {0xbc01bc01u, 0x3c013c00u}},
        {0xd0328088u, 0x0005001bu, {0x3f802fffu, 0x3f803001u, 0xbf801000u, 0xbf803000u}, {0xbc003c01u, 0x3c01bc01u}},
        {0xd0328088u, 0x000000e4u, {0x477fe000u, 0x477fef00u, 0x477ff000u, 0x477fff00u}, {0x7bff7bffu, 0x7bff7bffu}},
        {0xd0328088u, 0x000f00e4u, {0x477fe000u, 0x477fef00u, 0x477ff000u, 0x477fff00u}, {0xfbfffbffu, 0xfbfffbffu}},
        {0xd0328088u, 0x0005001bu, {0x477fe000u, 0x477fef00u, 0x477ff000u, 0x477fff00u}, {0x7bfffbffu, 0x7bfffbffu}},
        {0xd0328088u, 0x000000e4u, {0x47800000u, 0x49742400u, 0xc77fe000u, 0xc77ff000u}, {0x7c007c00u, 0xfbfffbffu}},
        {0xd0328088u, 0x000f00e4u, {0x47800000u, 0x49742400u, 0xc77fe000u, 0xc77ff000u}, {0xfc00fc00u, 0x7bff7bffu}},
        {0xd0328088u, 0x0005001bu, {0x47800000u, 0x49742400u, 0xc77fe000u, 0xc77ff000u}, {0xfbff7bffu, 0x7c00fc00u}},
        {0xd0328088u, 0x000000e4u, {0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00000u}, {0xfc007c00u, 0xfc007c00u}},
        {0xd0328088u, 0x000f00e4u, {0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00000u}, {0x7c00fc00u, 0x7c00fc00u}},
        {0xd0328088u, 0x0005001bu, {0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00000u}, {0x7c007c00u, 0x7c007c00u}},
        {0xd0328088u, 0x000000e4u, {0x7f800001u, 0xff800001u, 0x7fc12345u, 0xffd54321u}, {0xfc017c01u, 0xff217f45u}},
        {0xd0328088u, 0x000f00e4u, {0x7f800001u, 0xff800001u, 0x7fc12345u, 0xffd54321u}, {0x7c01fc01u, 0x7f21ff45u}},
        {0xd0328088u, 0x0005001bu, {0x7f800001u, 0xff800001u, 0x7fc12345u, 0xffd54321u}, {0x7f457f21u, 0x7c017c01u}},
        {0xd0328088u, 0x000000e4u, {0x7fa5a5a5u, 0xffbfffffu, 0x7fffffffu, 0xffffffffu}, {0xffff7da5u, 0xffff7fffu}},
        {0xd0328088u, 0x000f00e4u, {0x7fa5a5a5u, 0xffbfffffu, 0x7fffffffu, 0xffffffffu}, {0x7ffffda5u, 0x7fffffffu}},
        {0xd0328088u, 0x0005001bu, {0x7fa5a5a5u, 0xffbfffffu, 0x7fffffffu, 0xffffffffu}, {0x7fff7fffu, 0x7da57fffu}},
        {0xd0328088u, 0x000000e4u, {0x3f800000u, 0xc0000000u, 0x3eaa7efau, 0x40490fd0u}, {0xc0003c00u, 0x42483553u}},
        {0xd0328088u, 0x000f00e4u, {0x3f800000u, 0xc0000000u, 0x3eaa7efau, 0x40490fd0u}, {0x4000bc00u, 0xc248b553u}},
        {0xd0328088u, 0x0005001bu, {0x3f800000u, 0xc0000000u, 0x3eaa7efau, 0x40490fd0u}, {0x3553c248u, 0x3c004000u}},
        {0xd0328088u, 0x000000e4u, {0x7fc00000u, 0x3f800000u, 0x477ff000u, 0xff800000u}, {0x3c007c00u, 0xfc007bffu}},
        {0xd0328088u, 0x000f00e4u, {0x7fc00000u, 0x3f800000u, 0x477ff000u, 0xff800000u}, {0xbc00fc00u, 0x7c00fbffu}},
        {0xd0328088u, 0x0005001bu, {0x7fc00000u, 0x3f800000u, 0x477ff000u, 0xff800000u}, {0x7bff7c00u, 0x7c00bc00u}},
        {0xd0328088u, 0x000000e4u, {0x3f800000u, 0x7f800001u, 0x33800000u, 0x477fe000u}, {0x7c013c00u, 0x7bff0000u}},
        {0xd0328088u, 0x000f00e4u, {0x3f800000u, 0x7f800001u, 0x33800000u, 0x477fe000u}, {0xfc01bc00u, 0xfbff8000u}},
        {0xd0328088u, 0x0005001bu, {0x3f800000u, 0x7f800001u, 0x33800000u, 0x477fe000u}, {0x0000fbffu, 0x3c00fc01u}},
        {0xd0328088u, 0x000000e4u, {0x7f800000u, 0x00000000u, 0x477fef00u, 0x33000001u}, {0x00007c00u, 0x00007bffu}},
        {0xd0328088u, 0x000f00e4u, {0x7f800000u, 0x00000000u, 0x477fef00u, 0x33000001u}, {0x8000fc00u, 0x8000fbffu}},
        {0xd0328088u, 0x0005001bu, {0x7f800000u, 0x00000000u, 0x477fef00u, 0x33000001u}, {0x7bff8000u, 0x7c008000u}},
        {0xd0328088u, 0x000000e4u, {0xff800000u, 0x80000000u, 0x80000001u, 0x3f801000u}, {0x8000fc00u, 0x3c008000u}},
        {0xd0328088u, 0x000f00e4u, {0xff800000u, 0x80000000u, 0x80000001u, 0x3f801000u}, {0x00007c00u, 0xbc000000u}},
        {0xd0328088u, 0x0005001bu, {0xff800000u, 0x80000000u, 0x80000001u, 0x3f801000u}, {0x8000bc00u, 0xfc000000u}},
        {0xd0328088u, 0x000000e4u, {0x477fef00u, 0x477ff000u, 0x477fe000u, 0x477fff00u}, {0x7bff7bffu, 0x7bff7bffu}},
        {0xd0328088u, 0x000f00e4u, {0x477fef00u, 0x477ff000u, 0x477fe000u, 0x477fff00u}, {0xfbfffbffu, 0xfbfffbffu}},
        {0xd0328088u, 0x0005001bu, {0x477fef00u, 0x477ff000u, 0x477fe000u, 0x477fff00u}, {0x7bfffbffu, 0x7bfffbffu}},
        {0xd0328088u, 0x000000e4u, {0x7f7fffffu, 0xff7fffffu, 0x00800000u, 0x80800000u}, {0xfc007c00u, 0x80000000u}},
        {0xd0328088u, 0x000f00e4u, {0x7f7fffffu, 0xff7fffffu, 0x00800000u, 0x80800000u}, {0x7c00fc00u, 0x00008000u}},
        {0xd0328088u, 0x0005001bu, {0x7f7fffffu, 0xff7fffffu, 0x00800000u, 0x80800000u}, {0x00000000u, 0x7c007c00u}},
        {0xd0328088u, 0x000000e4u, {0x38000001u, 0x37ffffffu, 0x33800001u, 0x337fffffu}, {0x00000000u, 0x00000000u}},
        {0xd0328088u, 0x000f00e4u, {0x38000001u, 0x37ffffffu, 0x33800001u, 0x337fffffu}, {0x80008000u, 0x80008000u}},
        {0xd0328088u, 0x0005001bu, {0x38000001u, 0x37ffffffu, 0x33800001u, 0x337fffffu}, {0x00008000u, 0x00008000u}},
        {0xd0328088u, 0x000000e4u, {0x33400000u, 0x34200000u, 0x34400000u, 0x34600000u}, {0x00000000u, 0x00000000u}},
        {0xd0328088u, 0x000f00e4u, {0x33400000u, 0x34200000u, 0x34400000u, 0x34600000u}, {0x80008000u, 0x80008000u}},
        {0xd0328088u, 0x0005001bu, {0x33400000u, 0x34200000u, 0x34400000u, 0x34600000u}, {0x00008000u, 0x00008000u}},
        {0xd0328088u, 0x000000e4u, {0x3eaaaaabu, 0xbeaaaaabu, 0x3dcccccdu, 0x42c80000u}, {0xb5553555u, 0x56402e66u}},
        {0xd0328088u, 0x000f00e4u, {0x3eaaaaabu, 0xbeaaaaabu, 0x3dcccccdu, 0x42c80000u}, {0x3555b555u, 0xd640ae66u}},
        {0xd0328088u, 0x0005001bu, {0x3eaaaaabu, 0xbeaaaaabu, 0x3dcccccdu, 0x42c80000u}, {0x2e66d640u, 0x35553555u}},
        {0xd0328088u, 0x000000e4u, {0x40001000u, 0x40000fffu, 0x40001001u, 0x40003000u}, {0x40004000u, 0x40014000u}},
        {0xd0328088u, 0x000f00e4u, {0x40001000u, 0x40000fffu, 0x40001001u, 0x40003000u}, {0xc000c000u, 0xc001c000u}},
        {0xd0328088u, 0x0005001bu, {0x40001000u, 0x40000fffu, 0x40001001u, 0x40003000u}, {0x4000c001u, 0x4000c000u}},
        {0xd0328088u, 0x000000e4u, {0x7fc00001u, 0xffc00001u, 0x7f800002u, 0xff800002u}, {0xfc017c01u, 0xfc027c02u}},
        {0xd0328088u, 0x000f00e4u, {0x7fc00001u, 0xffc00001u, 0x7f800002u, 0xff800002u}, {0x7c01fc01u, 0x7c02fc02u}},
        {0xd0328088u, 0x0005001bu, {0x7fc00001u, 0xffc00001u, 0x7f800002u, 0xff800002u}, {0x7c027c02u, 0x7c017c01u}},
        {0xd0328088u, 0x000000e4u, {0x80000000u, 0x00000000u, 0x7fc00000u, 0x3f800000u}, {0x00008000u, 0x3c007c00u}},
        {0xd0328088u, 0x000f00e4u, {0x80000000u, 0x00000000u, 0x7fc00000u, 0x3f800000u}, {0x80000000u, 0xbc00fc00u}},
        {0xd0328088u, 0x0005001bu, {0x80000000u, 0x00000000u, 0x7fc00000u, 0x3f800000u}, {0x7c00bc00u, 0x80008000u}},
        {0xd0328088u, 0x000000e4u, {0x477fffffu, 0x47800001u, 0x477ff001u, 0x477fefffu}, {0x7c007bffu, 0x7bff7bffu}},
        {0xd0328088u, 0x000f00e4u, {0x477fffffu, 0x47800001u, 0x477ff001u, 0x477fefffu}, {0xfc00fbffu, 0xfbfffbffu}},
        {0xd0328088u, 0x0005001bu, {0x477fffffu, 0x47800001u, 0x477ff001u, 0x477fefffu}, {0x7bfffbffu, 0x7bfffc00u}},
        {0xd0328088u, 0x000000e4u, {0xc0600000u, 0x12345678u, 0x8abcdef0u, 0x3727c5acu}, {0x0000c300u, 0x00008000u}},
        {0xd0328088u, 0x000f00e4u, {0xc0600000u, 0x12345678u, 0x8abcdef0u, 0x3727c5acu}, {0x80004300u, 0x80000000u}},
        {0xd0328088u, 0x0005001bu, {0xc0600000u, 0x12345678u, 0x8abcdef0u, 0x3727c5acu}, {0x80008000u, 0xc3008000u}},
        {0xd0328088u, 0x000000e4u, {0x00000002u, 0xb8800000u, 0x3f000000u, 0xff800000u}, {0x84000000u, 0xfc003800u}},
        {0xd0328088u, 0x000f00e4u, {0x00000002u, 0xb8800000u, 0x3f000000u, 0xff800000u}, {0x04008000u, 0x7c00b800u}},
        {0xd0328088u, 0x0005001bu, {0x00000002u, 0xb8800000u, 0x3f000000u, 0xff800000u}, {0x38007c00u, 0x00000400u}},
    };
    static const struct { uint32_t pfx, src, want[4]; } bytes[30] = {
        {0x000000e4u, 0x00000000u, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {0x000f00e4u, 0x00000000u, {0x00000000u, 0x00000000u, 0x00000000u, 0x80000000u}},
        {0x0005001bu, 0x00000000u, {0x00000000u, 0x00000000u, 0x00000000u, 0x80000000u}},
        {0x000000e4u, 0xffffffffu, {0xff000000u, 0xff000000u, 0xff000000u, 0xff000000u}},
        {0x000f00e4u, 0xffffffffu, {0xff000000u, 0xff000000u, 0xff000000u, 0x7f000000u}},
        {0x0005001bu, 0xffffffffu, {0xff000000u, 0xff000000u, 0xff000000u, 0x7f000000u}},
        {0x000000e4u, 0x7f80ff01u, {0x01000000u, 0xff000000u, 0x80000000u, 0x7f000000u}},
        {0x000f00e4u, 0x7f80ff01u, {0x01000000u, 0xff000000u, 0x80000000u, 0xff000000u}},
        {0x0005001bu, 0x7f80ff01u, {0x01000000u, 0xff000000u, 0x80000000u, 0xff000000u}},
        {0x000000e4u, 0x80402010u, {0x10000000u, 0x20000000u, 0x40000000u, 0x80000000u}},
        {0x000f00e4u, 0x80402010u, {0x10000000u, 0x20000000u, 0x40000000u, 0x00000000u}},
        {0x0005001bu, 0x80402010u, {0x10000000u, 0x20000000u, 0x40000000u, 0x00000000u}},
        {0x000000e4u, 0x01020304u, {0x04000000u, 0x03000000u, 0x02000000u, 0x01000000u}},
        {0x000f00e4u, 0x01020304u, {0x04000000u, 0x03000000u, 0x02000000u, 0x81000000u}},
        {0x0005001bu, 0x01020304u, {0x04000000u, 0x03000000u, 0x02000000u, 0x81000000u}},
        {0x000000e4u, 0xfedcba98u, {0x98000000u, 0xba000000u, 0xdc000000u, 0xfe000000u}},
        {0x000f00e4u, 0xfedcba98u, {0x98000000u, 0xba000000u, 0xdc000000u, 0x7e000000u}},
        {0x0005001bu, 0xfedcba98u, {0x98000000u, 0xba000000u, 0xdc000000u, 0x7e000000u}},
        {0x000000e4u, 0x3f800000u, {0x00000000u, 0x00000000u, 0x80000000u, 0x3f000000u}},
        {0x000f00e4u, 0x3f800000u, {0x00000000u, 0x00000000u, 0x80000000u, 0xbf000000u}},
        {0x0005001bu, 0x3f800000u, {0x00000000u, 0x00000000u, 0x80000000u, 0xbf000000u}},
        {0x000000e4u, 0x7fc00000u, {0x00000000u, 0x00000000u, 0xc0000000u, 0x7f000000u}},
        {0x000f00e4u, 0x7fc00000u, {0x00000000u, 0x00000000u, 0xc0000000u, 0xff000000u}},
        {0x0005001bu, 0x7fc00000u, {0x00000000u, 0x00000000u, 0xc0000000u, 0xff000000u}},
        {0x000000e4u, 0x00000001u, {0x01000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {0x000f00e4u, 0x00000001u, {0x01000000u, 0x00000000u, 0x00000000u, 0x80000000u}},
        {0x0005001bu, 0x00000001u, {0x01000000u, 0x00000000u, 0x00000000u, 0x80000000u}},
        {0x000000e4u, 0x00ff00ffu, {0xff000000u, 0x00000000u, 0xff000000u, 0x00000000u}},
        {0x000f00e4u, 0x00ff00ffu, {0xff000000u, 0x00000000u, 0xff000000u, 0x80000000u}},
        {0x0005001bu, 0x00ff00ffu, {0xff000000u, 0x00000000u, 0xff000000u, 0x80000000u}},
    };
    int bad = 0;
    uint8_t si[4], di[4];
    CpuState s, before;
    vreg_idx(0x00, 4, si);
    for (unsigned c = 0; c < sizeof(seeds) / sizeof(seeds[0]); c++) {
        setup_identity_compute(&s);
        for (int k = 0; k < 8; k++) s.vfpuCtrl[8 + k] = seeds[c].pre[k];
        s.vi[si[0]] = seeds[c].seed;
        int ok = sr_vfpu_interp(&s, 0xd0200000u) == SR_VFPU_STATE;
        for (int k = 0; k < 8; k++) ok &= s.vfpuCtrl[8 + k] == seeds[c].want[k];
        CHECKB(bad, ok, "vrnds.s seeds the measured RCX words");
    }
    for (unsigned c = 0; c < sizeof(draws) / sizeof(draws[0]); c++) {
        const uint32_t w = draws[c].word;
        const int n = ((w >> 7) & 1) + ((w >> 14) & 2) + 1;
        setup_identity_compute(&s);
        for (int k = 0; k < 8; k++) s.vfpuCtrl[8 + k] = draws[c].pre[k];
        int ok = sr_vfpu_interp(&s, w) == SR_VFPU_COMPUTE;
        for (int i = 0; i < n; i++) ok &= s.vi[si[i]] == draws[c].lanes[i];
        for (int k = 0; k < 8; k++) ok &= s.vfpuCtrl[8 + k] == draws[c].rcx[k];
        CHECKB(bad, ok, "wide vrndi/vrndf draw the measured lanes, last lane first");
    }
    for (unsigned c = 0; c < sizeof(halves) / sizeof(halves[0]); c++) {
        const uint32_t w = halves[c].word;
        const int words = (w & 0x8000u) ? 2 : 1;
        setup_identity_compute(&s);
        s.vfpuCtrl[0] = halves[c].pfx;
        for (int i = 0; i < 4; i++) s.vi[si[i]] = halves[c].src[i];
        vreg_idx(0x08, words, di);
        int ok = sr_vfpu_interp(&s, w) == SR_VFPU_COMPUTE;
        for (int j = 0; j < words; j++) ok &= s.vi[di[j]] == halves[c].want[j];
        ok &= s.vfpuCtrl[0] == 0xe4u;
        CHECKB(bad, ok, "vf2h packs the measured halves");
    }
    for (unsigned c = 0; c < sizeof(bytes) / sizeof(bytes[0]); c++) {
        setup_identity_compute(&s);
        s.vfpuCtrl[0] = bytes[c].pfx;
        s.vi[si[0]] = bytes[c].src;
        vreg_idx(0x08, 4, di);
        before = s;
        const int rc = sr_vfpu_interp(&s, 0xd0390008u);
        if (bytes[c].pfx == 0x0005001bu) {
            CHECKB(bad, rc == SR_VFPU_OTHER && !memcmp(&s, &before, sizeof(s)),
                   "vc2i.s under a swizzle prefix refuses with no state change");
            continue;
        }
        int ok = rc == SR_VFPU_COMPUTE;
        for (int i = 0; i < 4; i++) ok &= s.vi[di[i]] == bytes[c].want[i];
        CHECKB(bad, ok, "vc2i.s widens the measured bytes");
    }
    /* Unmeasured prefixes and widths refuse with no state change. */
    static const struct { uint32_t word, spfx, dpfx; } refuse[] = {
        {0xd0320008u, 0xe4u, 0u},         /* vf2h.s */
        {0xd0328008u, 0xe4u, 0u},         /* vf2h.t */
        {0xd0390088u, 0xe4u, 0u},         /* vc2i.p */
    };
    for (unsigned c = 0; c < sizeof(refuse) / sizeof(refuse[0]); c++) {
        setup_identity_compute(&s);
        s.vfpuCtrl[0] = refuse[c].spfx;
        s.vfpuCtrl[2] = refuse[c].dpfx;
        for (int i = 0; i < 4; i++) s.vi[si[i]] = 0x3f800000u + (uint32_t)i;
        before = s;
        CHECKB(bad, sr_vfpu_interp(&s, refuse[c].word) == SR_VFPU_OTHER &&
                        !memcmp(&s, &before, sizeof(s)),
               "an unmeasured vrnd/vf2h/vc2i form refuses with no state change");
    }
    return bad;
}

/* vfad and vavg against PSP-VFPU-FUNNEL-001 (PSP-3000, 2026-10-29, issue #326): every pass-0
 * cell of the measured stream, whose second pass was identical. Each cell is the
 * production interpreter on vfad/vavg S200, C000 with the operand set in C000, the S
 * prefix in force and a VFPU_CC preset; only S200 may change, the prefix is consumed and
 * CC is untouched. wzyx at .p and .t swizzles past the width: a lane that reads outside adds
 * nothing, and a lane past the width that reads inside joins the sum (PSP-VFPU-PREFIX-002). */
static int check_psp_measured_funnel(void) {
    static const uint32_t ops[26][4] = {
        {0x4b800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
        {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x4b800000u},
        {0x3f800000u, 0x33800000u, 0x33800000u, 0x00000000u},
        {0x33800000u, 0x33800000u, 0x3f800000u, 0x00000000u},
        {0x7149f2cau, 0xf149f2cau, 0x40400000u, 0x00000000u},
        {0x40400000u, 0x7149f2cau, 0xf149f2cau, 0x00000000u},
        {0x40a00000u, 0x00000000u, 0x00000000u, 0x00000000u},
        {0x40e00000u, 0x00000000u, 0x00000000u, 0x00000000u},
        {0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u},
        {0x42c80000u, 0x00000000u, 0x00000000u, 0x00000000u},
        {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
        {0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u},
        {0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u},
        {0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u},
        {0x7f800000u, 0xff800000u, 0x3f800000u, 0x3f800000u},
        {0x7f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
        {0x7fc00000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
        {0x3f800000u, 0x3f800000u, 0x7f800001u, 0x3f800000u},
        {0xffc00001u, 0x00000000u, 0x00000000u, 0x00000000u},
        {0x00000001u, 0x00000001u, 0x00000000u, 0x00000000u},
        {0x00400000u, 0x00400000u, 0x00000000u, 0x00000000u},
        {0x7f7fffffu, 0x7f7fffffu, 0x00000000u, 0x00000000u},
        {0xff7fffffu, 0xff7fffffu, 0x00000000u, 0x00000000u},
        {0x3f800001u, 0x3f800001u, 0x3f800001u, 0x3f800001u},
        {0x3fc00000u, 0x40100000u, 0xbe000000u, 0x322bcc77u},
        {0x7149f2cau, 0x40400000u, 0xf149f2cau, 0x00000000u},
    };
    /* want[form][size][prefix][set]: form vfad/vavg, size .p/.t/.q, prefix none/negate-all/wzyx. */
    static const uint32_t want[2][3][3][26] = {
        {
            {
                {0x4b800000u, 0x40000000u, 0x3f800000u, 0x34000000u, 0x00000000u, 0x7149f2cau,
                 0x40a00000u, 0x40e00000u, 0x3f800000u, 0x42c80000u, 0x40000000u, 0x40400000u,
                 0x00000000u, 0x00000000u, 0x7f800001u, 0x7f800000u, 0x7f800001u, 0x40000000u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0x7f800000u, 0xff800000u, 0x40000001u,
                 0x40700000u, 0x7149f2cau},
                {0xcb800000u, 0xc0000000u, 0xbf800000u, 0xb4000000u, 0x00000000u, 0xf149f2cau,
                 0xc0a00000u, 0xc0e00000u, 0xbf800000u, 0xc2c80000u, 0xc0000000u, 0xc0400000u,
                 0x00000000u, 0x00000000u, 0x7f800001u, 0xff800000u, 0x7f800001u, 0xc0000000u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0xff800000u, 0x7f800000u, 0xc0000001u,
                 0xc0700000u, 0xf149f2cau},
                {0x4b7ffffeu, 0x00000000u, 0x3f7ffffeu, 0x00000000u, 0x71c9f2cau, 0xf149f2cau,
                 0x40a00000u, 0x40e00000u, 0x3f800000u, 0x42c80000u, 0x00000000u, 0xbf800000u,
                 0x00000000u, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7f800001u, 0x00000000u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
                 0xbf400000u, 0x7149f2cau},
            },
            {
                {0x4b800001u, 0x40400000u, 0x3f800001u, 0x3f800001u, 0x00000000u, 0x00000000u,
                 0x40a00000u, 0x40e00000u, 0x3f800000u, 0x42c80000u, 0x40400000u, 0x40c00000u,
                 0x00000000u, 0x00000000u, 0x7f800001u, 0x7f800000u, 0x7f800001u, 0x7f800001u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0x7f800000u, 0xff800000u, 0x40400002u,
                 0x40680000u, 0x00000000u},
                {0xcb800001u, 0xc0400000u, 0xbf800001u, 0xbf800001u, 0x00000000u, 0x00000000u,
                 0xc0a00000u, 0xc0e00000u, 0xbf800000u, 0xc2c80000u, 0xc0400000u, 0xc0c00000u,
                 0x00000000u, 0x00000000u, 0x7f800001u, 0xff800000u, 0x7f800001u, 0x7f800001u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0xff800000u, 0x7f800000u, 0xc0400002u,
                 0xc0680000u, 0x00000000u},
                {0x4b800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x71c9f2cau, 0xf1c9f2cau,
                 0x40a00000u, 0x40e00000u, 0x3f800000u, 0x42c80000u, 0x3f800000u, 0x40000000u,
                 0x00000000u, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7f800001u, 0x7f800001u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x3f800001u,
                 0xbf600000u, 0x00000000u},
            },
            {
                {0x4b800001u, 0x4b800001u, 0x3f800001u, 0x3f800001u, 0x00000000u, 0x00000000u,
                 0x40a00000u, 0x40e00000u, 0x3f800000u, 0x42c80000u, 0x40400000u, 0x41200000u,
                 0x00000000u, 0x00000000u, 0x7f800001u, 0x7f800000u, 0x7f800001u, 0x7f800001u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0x7f800000u, 0xff800000u, 0x40800001u,
                 0x40680000u, 0x00000000u},
                {0xcb800001u, 0xcb800001u, 0xbf800001u, 0xbf800001u, 0x00000000u, 0x00000000u,
                 0xc0a00000u, 0xc0e00000u, 0xbf800000u, 0xc2c80000u, 0xc0400000u, 0xc1200000u,
                 0x00000000u, 0x00000000u, 0x7f800001u, 0xff800000u, 0x7f800001u, 0x7f800001u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0xff800000u, 0x7f800000u, 0xc0800001u,
                 0xc0680000u, 0x00000000u},
                {0x4b7ffffeu, 0xcb7ffffeu, 0x3f800000u, 0x3f800000u, 0x71c9f2cau, 0xf1c9f2cau,
                 0x40a00000u, 0x40e00000u, 0x3f800000u, 0x42c80000u, 0x3f800000u, 0xc0000000u,
                 0x00000000u, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7f800001u, 0x7f800001u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
                 0xbf600000u, 0x00000000u},
            },
        },
        {
            {
                {0x4b000000u, 0x3f800000u, 0x3f000000u, 0x33800000u, 0x00000000u, 0x70c9f2cau,
                 0x40200000u, 0x40600000u, 0x3f000000u, 0x42480000u, 0x3f800000u, 0x3fc00000u,
                 0x00000000u, 0x00000000u, 0x7f800001u, 0x7f800000u, 0x7f800001u, 0x3f800000u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0x7f7fffffu, 0xff7fffffu, 0x3f800001u,
                 0x3ff00000u, 0x70c9f2cau},
                {0xcb000000u, 0xbf800000u, 0xbf000000u, 0xb3800000u, 0x00000000u, 0xf0c9f2cau,
                 0xc0200000u, 0xc0600000u, 0xbf000000u, 0xc2480000u, 0xbf800000u, 0xbfc00000u,
                 0x00000000u, 0x00000000u, 0x7f800001u, 0xff800000u, 0x7f800001u, 0xbf800000u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0xff7fffffu, 0x7f7fffffu, 0xbf800001u,
                 0xbff00000u, 0xf0c9f2cau},
                {0x4afffffeu, 0x00000000u, 0x3efffffeu, 0x00000000u, 0x7149f2cau, 0xf0c9f2cau,
                 0x40200000u, 0x40600000u, 0x3f000000u, 0x42480000u, 0x00000000u, 0xbf000000u,
                 0x00000000u, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7f800001u, 0x00000000u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
                 0xbec00000u, 0x70c9f2cau},
            },
            {
                {0x4aaaaaacu, 0x3f800000u, 0x3eaaaaacu, 0x3eaaaaacu, 0x00000000u, 0x00000000u,
                 0x3fd55555u, 0x40155556u, 0x3eaaaaabu, 0x42055556u, 0x3f800000u, 0x40000000u,
                 0x00000000u, 0x00000000u, 0x7f800001u, 0x7f800000u, 0x7f800001u, 0x7f800001u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0x7f2aaaaau, 0xff2aaaaau, 0x3f800001u,
                 0x3f9aaaabu, 0x00000000u},
                {0xcaaaaaacu, 0xbf800000u, 0xbeaaaaacu, 0xbeaaaaacu, 0x00000000u, 0x00000000u,
                 0xbfd55555u, 0xc0155556u, 0xbeaaaaabu, 0xc2055556u, 0xbf800000u, 0xc0000000u,
                 0x00000000u, 0x00000000u, 0x7f800001u, 0xff800000u, 0x7f800001u, 0x7f800001u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0xff2aaaaau, 0x7f2aaaaau, 0xbf800001u,
                 0xbf9aaaabu, 0x00000000u},
                {0x4aaaaaabu, 0x3eaaaaabu, 0x3eaaaaabu, 0x3eaaaaabu, 0x7106a1dcu, 0xf106a1dcu,
                 0x3fd55555u, 0x40155556u, 0x3eaaaaabu, 0x42055556u, 0x3eaaaaabu, 0x3f2aaaabu,
                 0x00000000u, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7f800001u, 0x7f800001u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x3eaaaaacu,
                 0xbe955554u, 0x00000000u},
            },
            {
                {0x4a800001u, 0x4a800001u, 0x3e800001u, 0x3e800001u, 0x00000000u, 0x00000000u,
                 0x3fa00000u, 0x3fe00000u, 0x3e800000u, 0x41c80000u, 0x3f400000u, 0x40200000u,
                 0x00000000u, 0x00000000u, 0x7f800001u, 0x7f800000u, 0x7f800001u, 0x7f800001u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0x7effffffu, 0xfeffffffu, 0x3f800001u,
                 0x3f680000u, 0x00000000u},
                {0xca800001u, 0xca800001u, 0xbe800001u, 0xbe800001u, 0x00000000u, 0x00000000u,
                 0xbfa00000u, 0xbfe00000u, 0xbe800000u, 0xc1c80000u, 0xbf400000u, 0xc0200000u,
                 0x00000000u, 0x00000000u, 0x7f800001u, 0xff800000u, 0x7f800001u, 0x7f800001u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0xfeffffffu, 0x7effffffu, 0xbf800001u,
                 0xbf680000u, 0x00000000u},
                {0x4a7ffffeu, 0xca7ffffeu, 0x3e800000u, 0x3e800000u, 0x70c9f2cau, 0xf0c9f2cau,
                 0x3fa00000u, 0x3fe00000u, 0x3e800000u, 0x41c80000u, 0x3e800000u, 0xbf000000u,
                 0x00000000u, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7f800001u, 0x7f800001u,
                 0x7f800001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
                 0xbe600000u, 0x00000000u},
            },
        },
    };
    static const uint32_t words[2][3] = {
        {0xd0460088u, 0xd0468008u, 0xd0468088u},
        {0xd0470088u, 0xd0478008u, 0xd0478088u},
    };
    static const uint32_t prefixes[3] = {0xe4u, 0xf00e4u, 0x5001bu};
    static const char *const forms[2] = {"vfad", "vavg"}, *const sizes = "ptq";
    int bad = 0;
    for (int f = 0; f < 2; f++) {
        for (int z = 0; z < 3; z++) {
            for (int p = 0; p < 3; p++) {
                for (int i = 0; i < 26; i++) {
                    CpuState s, before;
                    uint8_t si[4], di[1];
                    setup_identity_compute(&s);
                    for (int r = 0; r < 128; r++) s.vi[r] = 0x3f800000u | ((uint32_t)r << 16);
                    vreg_idx(0x00, 4, si);                     /* C000.q */
                    vreg_idx(0x08, 1, di);                     /* S200 */
                    for (int l = 0; l < 4; l++) s.vi[si[l]] = ops[i][l];
                    s.vfpuCtrl[0] = prefixes[p];
                    s.vfpuCtrl[3] = 0x15u;
                    before = s;
                    const int kind = sr_vfpu_interp(&s, words[f][z]);
                    before.vi[di[0]] = want[f][z][p][i];
                    before.vfpuCtrl[0] = 0xe4u;
                    const int ok = kind == SR_VFPU_COMPUTE && memcmp(s.vi, before.vi, sizeof(s.vi)) == 0 &&
                                   memcmp(s.vfpuCtrl, before.vfpuCtrl, sizeof(s.vfpuCtrl)) == 0;
                    g_checks++;
                    if (!ok) {
                        g_failures++;
                        bad = 1;
                        fprintf(stderr, "FAIL: PSP-VFPU-FUNNEL-001 %s.%c set %d prefix 0x%05x: "
                                "psp=0x%08x interp=0x%08x kind=%d\n", forms[f], sizes[z], i,
                                prefixes[p], want[f][z][p][i], s.vi[di[0]], kind);
                    }
                }
            }
        }
    }
    /* Abs and constant S lanes take the shared S prefix read. The first row is the word and
     * prefix a title runs: vfad.t over (x, x, -1), with lane 3's swizzle past the width unused. */
    static const struct { uint32_t w, sp, c000[4], want; } read_stage[] = {
        {0xd0468242u, 0x440d0u, {0x40400000u, 0u, 0u, 0u}, 0x40a00000u},  /* 3 + 3 - 1 = 5 */
        {0xd0468088u, 0x001e4u, {0xc0000000u, 0x3f800000u, 0u, 0u}, 0x40400000u},  /* |-2| + 1 */
        {0xd0468088u, 0x010e4u, {0x41200000u, 0x3f800000u, 0u, 0u}, 0x3f800000u},  /* 0 + 1 */
        {0xd0478088u, 0x020e4u, {0x40400000u, 0x41100000u, 0u, 0u}, 0x3f800000u},  /* vavg.q of
                                                                                    * (3, 1, 0, 0) */
        {0xd0460088u, 0x020ecu, {0x3f800000u, 0x41200000u, 0u, 0u}, 0x3fc00000u},  /* vfad.p: the
                                                                                    * constant 0.5's
                                                                                    * field 3 is past
                                                                                    * the width: 1.5 */
    };
    for (unsigned r = 0; r < sizeof(read_stage) / sizeof(read_stage[0]); r++) {
        CpuState s;
        uint8_t si[4], di[1];
        const int lanes = (read_stage[r].w & 0x8080u) == 0x8000u ? 3 : 4;
        setup_identity_compute(&s);
        vreg_idx((read_stage[r].w >> 8) & 0x7fu, lanes, si);
        vreg_idx(read_stage[r].w & 0x7fu, 1, di);
        for (int l = 0; l < lanes; l++) s.vi[si[l]] = read_stage[r].c000[l];
        s.vfpuCtrl[0] = read_stage[r].sp;
        const int kind = sr_vfpu_interp(&s, read_stage[r].w);
        g_checks++;
        if (kind != SR_VFPU_COMPUTE || s.vi[di[0]] != read_stage[r].want || s.vfpuCtrl[0] != 0xe4u) {
            g_failures++;
            bad = 1;
            fprintf(stderr, "FAIL: vfad/vavg S prefix read %u: want=0x%08x got=0x%08x kind=%d\n", r,
                    read_stage[r].want, s.vi[di[0]], kind);
        }
    }
    /* .s is unmeasured: refused. */
    static const struct { uint32_t w, ctrl0, ctrl1, ctrl2; } refuse[] = {
        {0xd0460008u, 0xe4u, 0xe4u, 0u},      /* vfad.s */
        {0xd0470008u, 0xe4u, 0xe4u, 0u},      /* vavg.s */
    };
    for (unsigned r = 0; r < sizeof(refuse) / sizeof(refuse[0]); r++) {
        CpuState s, before;
        setup_identity_compute(&s);
        s.vfpuCtrl[0] = refuse[r].ctrl0;
        s.vfpuCtrl[1] = refuse[r].ctrl1;
        s.vfpuCtrl[2] = refuse[r].ctrl2;
        before = s;
        const int kind = sr_vfpu_interp(&s, refuse[r].w);
        g_checks++;
        if (kind != SR_VFPU_OTHER || memcmp(&s, &before, sizeof(s)) != 0) {
            g_failures++;
            bad = 1;
            fprintf(stderr, "FAIL: PSP-VFPU-FUNNEL-001 unmeasured form %u word 0x%08x accepted\n",
                    r, refuse[r].w);
        }
    }
    return bad;
}

/* One vsgn/vbfy/vt4444 cell: the instruction word, the S prefix in force, the source
 * lanes and the expected destination lanes. `lanes` counts the destination lanes the
 * form writes; `measured` is 1 when every expected word is a PSP-3000 reading. */
struct vfpu9_cell {
    const char *name;
    uint32_t w, sprefix, src[4], want[4];
    int lanes, measured;
};

static int check_psp_measured_vfpu9(void) {
    /* PSP-3000, 2026-10-24 (issue #326): vsgn.s, vbfy1.p/.q, vbfy2.q and vt4444.q
     * measured from a fresh thread, 159 cells under no prefix, negate-all (vpfxs
     * 0xdc0f00e4) and wzyx with lanes 0/2 negated (0xdc05001b). Rows with measured=1
     * are words the PSP returned. Rows with measured=0 follow the rules those cells fix
     * (an off-tree replay of the production interpreter matches all 159 cells); they pin
     * shapes such as vbfy2 that no measured row below covers on its own. */
    static const struct vfpu9_cell cells[] = {
        /* vsgn: the raw sign bit decides for NaN and Inf; +-0 and denormals give +0. */
        {"vsgn.s +denormal", 0xd04a0405u, 0xe4u, {0x00000001u}, {0x00000000u}, 1, 1},
        {"vsgn.s +qNaN", 0xd04a0405u, 0xe4u, {0x7fc00000u}, {0x3f800000u}, 1, 1},
        {"vsgn.s -qNaN", 0xd04a0405u, 0xe4u, {0xffc00000u}, {0xbf800000u}, 1, 1},
        {"vsgn.s sNaN", 0xd04a0405u, 0xe4u, {0x7f800001u}, {0x3f800000u}, 1, 1},
        {"vsgn.s -0", 0xd04a0405u, 0xe4u, {0x80000000u}, {0x00000000u}, 1, 1},
        {"vsgn.s -denormal", 0xd04a0020u, 0xe4u, {0x80000001u}, {0x00000000u}, 1, 0},
        {"vsgn.s -Inf", 0xd04a0020u, 0xe4u, {0xff800000u}, {0xbf800000u}, 1, 0},
        /* vsgn.p/.t/.q (PSP-VFPU-VUS2I-001, probe case vfpu-vus2i, PSP-3000, 2026-11-08,
         * issue #326): the same rule at every width. The .p row is a probe cell; the .t and
         * .q rows mix lanes of different probe images and follow the rule (measured=0). */
        {"vsgn.p 2.5 -3.5", 0xd04a0088u, 0xe4u, {0x40200000u, 0xc0600000u},
         {0x3f800000u, 0xbf800000u}, 2, 1},
        {"vsgn.t specials", 0xd04a8008u, 0xe4u, {0x7f800001u, 0x80000001u, 0x00000000u},
         {0x3f800000u, 0x00000000u, 0x00000000u}, 3, 0},
        {"vsgn.q specials", 0xd04a8088u, 0xe4u,
         {0x80000000u, 0x00000001u, 0xffc00000u, 0x7f800000u},
         {0x00000000u, 0x00000000u, 0xbf800000u, 0x3f800000u}, 4, 0},
        /* vbfy1.q: inf - inf and NaN operands give the canonical 0x7f800001. */
        {"vbfy1.q specials", 0xd0428080u, 0xe4u,
         {0x7f800000u, 0xff800000u, 0x7fc00000u, 0x00000000u},
         {0x7f800001u, 0x7f800000u, 0x7f800001u, 0x7f800001u}, 4, 1},
        /* Forced negate OR-ed into the user S prefix: negate-all on (1,2,3,4) is
         * (+1,-1,+1,-1), not the butterfly of (-1,-2,-3,-4). */
        {"vbfy1.q 1234 negate-all", 0xd0428080u, 0xf00e4u,
         {0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u},
         {0x3f800000u, 0xbf800000u, 0x3f800000u, 0xbf800000u}, 4, 1},
        /* Denormal operands flush to a zero of their own sign: lane 3 is
         * -(0x00000001) + -0 = -0 (measured); lane 2 is -0 + 0 = +0. */
        {"vbfy1.q denormal flush", 0xd0428183u, 0xe4u,
         {0x3f800000u, 0x40000000u, 0x80000000u, 0x00000001u},
         {0x40400000u, 0xbf800000u, 0x00000000u, 0x80000000u}, 4, 0},
        /* A user S swizzle reaching outside the pair writes +0 to that lane. */
        {"vbfy1.p 12 wzyx", 0xd0420183u, 0x5001bu,
         {0x3f800000u, 0x40000000u}, {0x00000000u, 0x00000000u}, 2, 1},
        {"vbfy1.p 12", 0xd0420183u, 0xe4u,
         {0x3f800000u, 0x40000000u}, {0x40400000u, 0xbf800000u}, 2, 0},
        {"vbfy2.q 1234", 0xd0438183u, 0xe4u,
         {0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u},
         {0x40800000u, 0x40c00000u, 0xc0000000u, 0xc0000000u}, 4, 0},
        /* vt4444.q packs a quad into a pair; the S prefix acts on raw words. */
        {"vt4444.q listed", 0xd0599090u, 0xe4u,
         {0x00000000u, 0xffffffffu, 0x12345678u, 0x80ff00f0u},
         {0xffff0000u, 0x8f0f1357u}, 2, 1},
        {"vt4444.q listed negate-all", 0xd0599090u, 0xf00e4u,
         {0x00000000u, 0xffffffffu, 0x12345678u, 0x80ff00f0u},
         {0x7fff8000u, 0x0f0f9357u}, 2, 1},
    };
    int bad = 0;
    for (unsigned c = 0; c < sizeof(cells) / sizeof(cells[0]); c++) {
        const struct vfpu9_cell *k = &cells[c];
        const int n = vsize(k->w);
        uint8_t si[4], di[4];
        CpuState s;
        setup_identity_compute(&s);
        for (int i = 0; i < 128; i++) s.vi[i] = 0x3f800000u | ((uint32_t)i << 16);
        s.vfpuCtrl[0] = k->sprefix;
        s.vfpuCtrl[3] = 0x15u;
        vreg_idx((int)((k->w >> 8) & 0x7fu), n, si);
        for (int i = 0; i < n; i++) s.vi[si[i]] = k->src[i];
        CpuState before = s;
        vreg_idx((int)(k->w & 0x7fu), k->lanes, di);
        const int kind = sr_vfpu_interp(&s, k->w);
        int ok = kind == SR_VFPU_COMPUTE && s.vfpuCtrl[3] == 0x15u && s.vfpuCtrl[0] == 0xe4u;
        for (int i = 0; i < k->lanes; i++) {
            ok &= s.vi[di[i]] == k->want[i];
            before.vi[di[i]] = s.vi[di[i]];
        }
        /* Only the destination lanes change; the prefix is consumed, CC is untouched. */
        before.vfpuCtrl[0] = 0xe4u;
        ok &= memcmp(s.vi, before.vi, sizeof(s.vi)) == 0;
        ok &= memcmp(s.vfpuCtrl, before.vfpuCtrl, sizeof(s.vfpuCtrl)) == 0;
        g_checks++;
        if (!ok) {
            g_failures++;
            bad = 1;
            fprintf(stderr, "FAIL: PSP-3000 VFPU9 %s (%s) kind=%d got", k->name,
                    k->measured ? "measured" : "rule", kind);
            for (int i = 0; i < k->lanes; i++) fprintf(stderr, " %08x", s.vi[di[i]]);
            fprintf(stderr, "\n");
        }
    }
    /* Sizes the measurement does not support stay fail-closed with no state change. */
    static const uint32_t rejected[] = {
        0xd0420000u,  /* vbfy1.s */
        0xd0428000u,  /* vbfy1.t */
        0xd0430080u,  /* vbfy2.p */
        0xd0590080u,  /* vt4444.p */
        0xd0598000u,  /* vt4444.t */
    };
    for (unsigned r = 0; r < sizeof(rejected) / sizeof(rejected[0]); r++) {
        CpuState s;
        setup_state(&s);
        const CpuState before = s;
        const int kind = sr_vfpu_interp(&s, rejected[r]);
        CHECKB(bad, kind == SR_VFPU_OTHER && memcmp(&s, &before, sizeof(s)) == 0,
               "unmeasured vbfy/vt4444 width fails closed without consuming prefixes");
    }
    /* RCX0-7 at thread entry, read back through mfvc controls 136..143. */
    {
        static const uint32_t rcx[8] = {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u,
                                        0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u};
        CpuState s;
        memset(&s, 0, sizeof(s));
        sr_vfpu_thread_ctrl_init(&s);
        int ok = s.vfpuCtrl[0] == 0xe4u && s.vfpuCtrl[1] == 0xe4u && s.vfpuCtrl[2] == 0u;
        for (int i = 0; i < 8; i++) {
            ok &= sr_vfpu_interp(&s, cop2_transfer(3, 9, 136 + i)) == SR_VFPU_COMPUTE;
            ok &= s.r[9] == rcx[i];
        }
        CHECKB(bad, ok, "thread-entry RCX0-7 read back the PSP-3000 measured words");
    }
    return bad;
}

static int check_vrexp2_measured_words(void) {
    /* PSP-VFPU-TRANSCENDENTAL-001: the 63 words a PSP-3000 (6.61, 2026-10-15, probe build
     * 22b027f6) returned for vrexp2.s S002, S000, as {input, result} pairs: 20 special
     * encodings followed by 43 evenly spaced exponents; docs/HARDWARE_ORACLE.md indexes the
     * run. VREXP2 is exp2(-x): 1.0 for zero, 2.0 for -1.0 and 0.5 (0x3efffffc) for +1.0. Both
     * execution lanes run the probe's own words: the AOT body tools/codegen.py emits (via the
     * overlap-diff header) and the production interpreter. Both computed -exp2(x) before this
     * measurement, negative for every finite input. */
    static const uint32_t pairs[63][2] = {
        {0x00000000u, 0x3f800000u}, {0x80000000u, 0x3f800000u}, {0x00000001u, 0x3f800000u},
        {0x80000001u, 0x3f800000u}, {0x3f800000u, 0x3efffffcu}, {0xbf800000u, 0x40000000u},
        {0x3f000000u, 0x3f3504f0u}, {0xbf000000u, 0x3fb504f0u}, {0x40000000u, 0x3e7ffffcu},
        {0xc0000000u, 0x40800000u}, {0x00800000u, 0x3f7ffffcu}, {0x80800000u, 0x3f800000u},
        {0x7f000000u, 0x00000000u}, {0xff000000u, 0x7f800000u}, {0x7f800000u, 0x00000000u},
        {0xff800000u, 0x7f800000u}, {0x7fc00000u, 0x7f800001u}, {0xffc00000u, 0x7f800001u},
        {0x7f800001u, 0x7f800001u}, {0xff800001u, 0x7f800001u}, {0xc1760000u, 0x4725fed4u},
        {0xc16a0000u, 0x46c56728u}, {0xc15e0000u, 0x466ac0c4u}, {0xc1520000u, 0x460b95c0u},
        {0xc1460000u, 0x45a5fed4u}, {0xc13a0000u, 0x45456728u}, {0xc12e0000u, 0x44eac0c4u},
        {0xc1220000u, 0x448b95c0u}, {0xc1160000u, 0x4425fed4u}, {0xc10a0000u, 0x43c56728u},
        {0xc0fc0000u, 0x436ac0c4u}, {0xc0e40000u, 0x430b95c0u}, {0xc0cc0000u, 0x42a5fed4u},
        {0xc0b40000u, 0x42456728u}, {0xc09c0000u, 0x41eac0c4u}, {0xc0840000u, 0x418b95c0u},
        {0xc0580000u, 0x4125fed4u}, {0xc0280000u, 0x40c56728u}, {0xbff00000u, 0x406ac0c4u},
        {0xbf900000u, 0x400b95c0u}, {0xbec00000u, 0x3fa5fed4u}, {0x3ec00000u, 0x3f456728u},
        {0x3f900000u, 0x3eeac0c4u}, {0x3ff00000u, 0x3e8b95c0u}, {0x40280000u, 0x3e25fed4u},
        {0x40580000u, 0x3dc56728u}, {0x40840000u, 0x3d6ac0c4u}, {0x409c0000u, 0x3d0b95c0u},
        {0x40b40000u, 0x3ca5fed4u}, {0x40cc0000u, 0x3c456728u}, {0x40e40000u, 0x3beac0c4u},
        {0x40fc0000u, 0x3b8b95c0u}, {0x410a0000u, 0x3b25fed4u}, {0x41160000u, 0x3ac56728u},
        {0x41220000u, 0x3a6ac0c4u}, {0x412e0000u, 0x3a0b95c0u}, {0x413a0000u, 0x39a5fed4u},
        {0x41460000u, 0x39456728u}, {0x41520000u, 0x38eac0c4u}, {0x415e0000u, 0x388b95c0u},
        {0x416a0000u, 0x3825fed4u}, {0x41760000u, 0x37c56728u}, {0x41810000u, 0x376ac0c4u},
    };
    const int c = find_overlap_diff_case("vrexp2-s-measured");
    CHECK(c >= 0, "measured vrexp2 word is in the overlap-diff header");
    if (c < 0) return 1;
    const uint32_t w = overlap_diff_cases[c].w;
    uint8_t si[4], di[4];
    vreg_idx((int)((w >> 8) & 0x7fu), 1, si);
    vreg_idx((int)(w & 0x7fu), 1, di);
    int bad = 0;
    for (unsigned p = 0; p < sizeof(pairs) / sizeof(pairs[0]); p++) {
        CpuState aot, interp;
        setup_identity_compute(&aot);
        aot.vi[si[0]] = pairs[p][0];
        aot.vi[di[0]] = 0x7a5a5a5au; /* the probe's sentinel */
        interp = aot;
        overlap_diff_run_codegen(&aot, c);
        const int kind = sr_vfpu_interp(&interp, w);
        g_checks++;
        if (kind != SR_VFPU_COMPUTE || aot.vi[di[0]] != pairs[p][1] ||
            interp.vi[di[0]] != pairs[p][1]) {
            g_failures++;
            bad = 1;
            fprintf(stderr,
                    "FAIL: PSP-VFPU-TRANSCENDENTAL-001 vrexp2 in=0x%08x psp=0x%08x "
                    "aot=0x%08x interp=0x%08x kind=%d\n",
                    pairs[p][0], pairs[p][1], aot.vi[di[0]], interp.vi[di[0]], kind);
        }
    }
    return bad;
}

/* PSP-VFPU-CCCMOV-001 (PSP-3000, 2026-11-08, issue #326, probe case vfpu-cc-cmov, cells
 * vcmp-c<hh>-q-p0/p1): vcmp.q of C000 against C010 on the signed-zero and
 * denormal operand set a = (+0, -0, +den, -den), b = (-0, +0, +0, +den), preset CC 0, read after
 * vsync. A denormal operand compares as a zero, so EQ/LE/GE are true on all four lanes and
 * LT/NE/GT are false; EZ is true and NZ false for all four. Both lanes run the same words. */
static int check_vcmp_denormal_operands(void) {
    static const uint32_t cc[16] = {0x00, 0x3f, 0x00, 0x3f, 0x3f, 0x00, 0x3f, 0x00,
                                    0x3f, 0x00, 0x00, 0x00, 0x00, 0x3f, 0x3f, 0x3f};
    static const uint32_t a[4] = {0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u};
    static const uint32_t b[4] = {0x80000000u, 0x00000000u, 0x00000000u, 0x00000001u};
    int bad = 0;
    for (int cond = 0; cond < 16; cond++) {
        char name[32];
        snprintf(name, sizeof(name), "vcmp-q-c%02d-measured", cond);
        const int c = find_overlap_diff_case(name);
        CHECK(c >= 0, "measured vcmp word is in the overlap-diff header");
        if (c < 0) { bad = 1; continue; }
        CpuState aot, interp;
        setup_identity_compute(&aot);
        for (int i = 0; i < 4; i++) { aot.vi[i] = a[i]; aot.vi[4 + i] = b[i]; }
        interp = aot;
        overlap_diff_run_codegen(&aot, c);
        const int kind = sr_vfpu_interp(&interp, overlap_diff_cases[c].w);
        g_checks++;
        if (kind != SR_VFPU_STATE || aot.vfpuCtrl[3] != cc[cond] ||
            interp.vfpuCtrl[3] != cc[cond]) {
            g_failures++;
            bad = 1;
            fprintf(stderr, "FAIL: vcmp.q cond %d psp=0x%02x aot=0x%02x interp=0x%02x kind=%d\n",
                    cond, cc[cond], aot.vfpuCtrl[3], interp.vfpuCtrl[3], kind);
        }
    }
    return bad;
}

/* Runs vcmp.q C000, C010 with condition cond on lanes s and t in both lanes; nonzero on a miss. */
static int vcmp_q_cc_matches(int cond, const uint32_t s[4], const uint32_t t[4], uint32_t want,
                             const char *what) {
    char name[32];
    snprintf(name, sizeof(name), "vcmp-q-c%02d-measured", cond);
    const int c = find_overlap_diff_case(name);
    CHECK(c >= 0, "vcmp word is in the overlap-diff header");
    if (c < 0) return 1;
    CpuState aot, interp;
    setup_identity_compute(&aot);
    for (int i = 0; i < 4; i++) { aot.vi[i] = s[i]; aot.vi[4 + i] = t[i]; }
    interp = aot;
    overlap_diff_run_codegen(&aot, c);
    const int kind = sr_vfpu_interp(&interp, overlap_diff_cases[c].w);
    g_checks++;
    if (kind == SR_VFPU_STATE && aot.vfpuCtrl[3] == want && interp.vfpuCtrl[3] == want) return 0;
    g_failures++;
    fprintf(stderr, "FAIL: vcmp.q %s cond %d s=%08x,%08x,%08x,%08x want=0x%02x aot=0x%02x interp=0x%02x kind=%d\n",
            what, cond, s[0], s[1], s[2], s[3], want, aot.vfpuCtrl[3], interp.vfpuCtrl[3], kind);
    return 1;
}

/* vcmp.q with NaN and infinity lanes. pspautotests e37443a6 tests/cpu/vfpu/specials.expected
 * (recorded on a PSP), lines 2-5: s = (NaN, -NaN, +inf, -inf), NaN being 0x7fbfffff as that file
 * prints its inputs, against t = (1, NaN, 0, -inf), four NaNs, (+den, 0, -0, -den) and s itself;
 * all 16 conditions. glibc's isinf() returns -1 for -inf, and the shifted -1 set every CC bit above
 * its lane, so EI read 0x3c for the recorded 0x1c. The EI and NI rows below put -inf in lane 0 or
 * lane 1 of (1, 1, 1, 1); their words follow the measured CC rule of PSP-VFPU-CCCMOV-001 (lane j at
 * bit j, bit 4 the OR and bit 5 the AND of the lanes) and are derived, not recorded. */
static int check_vcmp_special_operands(void) {
    static const uint32_t s[4] = {0x7fbfffffu, 0xffbfffffu, 0x7f800000u, 0xff800000u};
    static const struct {
        uint32_t t[4];
        uint8_t cc[16];
    } recorded[] = {
        {{0x3f800000u, 0x7fbfffffu, 0x00000000u, 0xff800000u},
         {0x00, 0x18, 0x00, 0x18, 0x3f, 0x17, 0x1c, 0x14, 0x00, 0x13, 0x1c, 0x3f, 0x3f, 0x1c, 0x13, 0x00}},
        {{0x7fbfffffu, 0x7fbfffffu, 0x7fbfffffu, 0x7fbfffffu},
         {0x00, 0x00, 0x00, 0x00, 0x3f, 0x3f, 0x00, 0x00, 0x00, 0x13, 0x1c, 0x3f, 0x3f, 0x1c, 0x13, 0x00}},
        {{0x000116c2u, 0x00000000u, 0x80000000u, 0x800116c2u},
         {0x00, 0x00, 0x18, 0x18, 0x3f, 0x3f, 0x14, 0x14, 0x00, 0x13, 0x1c, 0x3f, 0x3f, 0x1c, 0x13, 0x00}},
        {{0x7fbfffffu, 0xffbfffffu, 0x7f800000u, 0xff800000u},
         {0x00, 0x1c, 0x00, 0x1c, 0x3f, 0x13, 0x1c, 0x00, 0x00, 0x13, 0x1c, 0x3f, 0x3f, 0x1c, 0x13, 0x00}},
    };
    static const struct {
        uint32_t s[4];
        uint8_t ei, ni;
    } derived[] = {
        {{0xff800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, 0x11, 0x1e},
        {{0x3f800000u, 0xff800000u, 0x3f800000u, 0x3f800000u}, 0x12, 0x1d},
    };
    static const uint32_t ones[4] = {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u};
    int bad = 0;
    for (unsigned r = 0; r < sizeof(recorded) / sizeof(recorded[0]); r++)
        for (int cond = 0; cond < 16; cond++)
            bad |= vcmp_q_cc_matches(cond, s, recorded[r].t, recorded[r].cc[cond], "specials.expected");
    for (unsigned r = 0; r < sizeof(derived) / sizeof(derived[0]); r++) {
        bad |= vcmp_q_cc_matches(10, derived[r].s, ones, derived[r].ei, "CC rule");
        bad |= vcmp_q_cc_matches(14, derived[r].s, ones, derived[r].ni, "CC rule");
    }
    return bad;
}

/* PSP-VFPU-BASICARITH-001 (PSP-3000, 2026-11-08, issue #326, probe case vfpu-basic-arith):
 * vadd, vsub, vmul, vscl, vdiv.s, vmin and vmax over
 * 20 operand classes, all 400 ordered pairs, identical at .s/.p/.t/.q for every form but vdiv,
 * which was run at .s only; its .q case here follows the same lane rule. The reference
 * below states the measured rule; it matched every one of the 400 pairs of each form in the
 * console's table (checked off-tree against the private decode). The literal cells pin
 * values quoted from that run independently of the reference. */
static const uint32_t ar_ops[20] = {
    0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x007fffffu, 0x807fffffu, 0x00800000u,
    0x80800000u, 0x3f800000u, 0xbf800000u, 0x7f000000u, 0xff000000u, 0x7f7fffffu, 0xff7fffffu,
    0x7f800000u, 0xff800000u, 0x7fc00011u, 0xffc00022u, 0x7f800033u, 0xff800044u};
static const char *const ar_opname[7] = {"vadd", "vsub", "vmul", "vdiv", "vscl", "vmin", "vmax"};

static uint32_t ar_daz(uint32_t b) { return (b & 0x7f800000u) == 0u ? (b & 0x80000000u) : b; }
static int ar_isnan(uint32_t b) { return (b & 0x7fffffffu) > 0x7f800000u; }
static int ar_isinf(uint32_t b) { return (b & 0x7fffffffu) == 0x7f800000u; }
static int ar_iszero(uint32_t b) { return (b & 0x7fffffffu) == 0u; }
static float ar_f(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static uint32_t ar_b(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }
static int64_t ar_key(uint32_t b) {
    b = ar_daz(b);
    return (b >> 31) ? -(int64_t)(b & 0x7fffffffu) : (int64_t)(b & 0x7fffffffu);
}

/* op: 0 vadd, 1 vsub, 2 vmul, 3 vdiv, 4 vscl (a lane times the scalar b), 5 vmin, 6 vmax. */
static uint32_t ar_ref(int op, uint32_t a, uint32_t b) {
    if (op == 5) return ar_key(a) < ar_key(b) ? a : b;
    if (op == 6) return ar_key(b) < ar_key(a) ? a : b;
    a = ar_daz(a);
    b = ar_daz(b);
    const int nan_in = ar_isnan(a) || ar_isnan(b);
    const uint32_t xs = (a ^ b) & 0x80000000u;
    uint32_t r;
    if (op == 0 || op == 1) {
        /* inf + (-inf) and inf - inf are the invalid operations. */
        if (nan_in || (ar_isinf(a) && ar_isinf(b) && (((a ^ b) >> 31) != (uint32_t)op)))
            return 0x7f800001u;
        r = ar_b(op == 0 ? ar_f(a) + ar_f(b) : ar_f(a) - ar_f(b));
    } else if (op == 3) {
        if (nan_in || (ar_isinf(a) && ar_isinf(b)) || (ar_iszero(a) && ar_iszero(b)))
            return 0x7f800001u | xs;
        r = ar_b(ar_f(a) / ar_f(b));
    } else {
        if (nan_in || (ar_isinf(a) && ar_iszero(b)) || (ar_iszero(a) && ar_isinf(b)))
            return 0x7f800001u | xs;
        r = ar_b(ar_f(a) * ar_f(b));
    }
    return ar_daz(r);
}

static int check_vfpu_basic_arith_measured(void) {
    int bad = 0, reported = 0;
    for (int op = 0; op < 7; op++) {
        for (int wide = 0; wide < 2; wide++) {
            char name[32];
            snprintf(name, sizeof(name), "arith-%s-%c", ar_opname[op], wide ? 'q' : 's');
            const int c = find_overlap_diff_case(name);
            CHECK(c >= 0, "basic-arith word is in the overlap-diff header");
            if (c < 0) { bad = 1; continue; }
            const uint32_t w = overlap_diff_cases[c].w;
            const int n = wide ? 4 : 1;
            for (int ia = 0; ia < 20; ia++) {
                for (int ib = 0; ib < 20; ib++) {
                    uint8_t si[4], ti[4], di[4];
                    uint32_t av[4], bv[4], want[4];
                    CpuState aot, interp;
                    setup_identity_compute(&aot);
                    for (int i = 0; i < 128; i++) aot.vi[i] = 0x7a5a5a00u + (uint32_t)i;
                    vreg_idx((int)((w >> 8) & 0x7fu), n, si);
                    vreg_idx((int)((w >> 16) & 0x7fu), op == 4 ? 1 : n, ti);
                    vreg_idx((int)(w & 0x7fu), n, di);
                    for (int k = 0; k < n; k++) {
                        av[k] = ar_ops[(ia + k) % 20];
                        bv[k] = op == 4 ? ar_ops[ib] : ar_ops[(ib + 3 * k) % 20];
                        want[k] = ar_ref(op, av[k], bv[k]);
                        aot.vi[si[k]] = av[k];
                        if (op != 4) aot.vi[ti[k]] = bv[k];
                    }
                    if (op == 4) aot.vi[ti[0]] = ar_ops[ib];
                    interp = aot;
                    overlap_diff_run_codegen(&aot, c);
                    const int kind = sr_vfpu_interp(&interp, w);
                    int ok = kind == SR_VFPU_COMPUTE && memcmp(aot.vi, interp.vi, sizeof(aot.vi)) == 0;
                    for (int k = 0; k < n; k++)
                        ok &= aot.vi[di[k]] == want[k] && interp.vi[di[k]] == want[k];
                    g_checks++;
                    if (!ok) {
                        g_failures++;
                        bad = 1;
                        if (reported++ < 12)
                            fprintf(stderr,
                                    "FAIL: %s a=0x%08x b=0x%08x psp=0x%08x aot=0x%08x interp=0x%08x\n",
                                    name, av[0], bv[0], want[0], aot.vi[di[0]], interp.vi[di[0]]);
                    }
                }
            }
        }
    }
    /* Literal cells quoted from the console's run (all at .s, lane 0). */
    static const struct { int op; uint32_t a, b, want; const char *what; } cells[] = {
        {5, 0x00000001u, 0x3f800000u, 0x00000001u, "vmin(+dmin, +1) keeps the denormal raw"},
        {5, 0x00000001u, 0x00000000u, 0x00000000u, "vmin(+dmin, +0): tie, second operand"},
        {6, 0x00000000u, 0x00000001u, 0x00000001u, "vmax(+0, +dmin): tie, second operand"},
        {5, 0x00000000u, 0x80000000u, 0x80000000u, "vmin(+0, -0) = -0"},
        {5, 0x80000000u, 0x00000000u, 0x00000000u, "vmin(-0, +0) = +0"},
        {6, 0x00000000u, 0x80000000u, 0x80000000u, "vmax(+0, -0) = -0"},
        {6, 0x80000000u, 0x00000000u, 0x00000000u, "vmax(-0, +0) = +0"},
        {6, 0x7f800000u, 0x7fc00011u, 0x7fc00011u, "vmax(+inf, +qNaN) = the NaN, payload kept"},
        {5, 0x7f800000u, 0x7fc00011u, 0x7f800000u, "vmin(+inf, +qNaN) = +inf"},
        {5, 0x3f800000u, 0xffc00022u, 0xffc00022u, "vmin(+1, -qNaN) = the NaN"},
        {0, 0x7fc00011u, 0x3f800000u, 0x7f800001u, "vadd with a NaN operand is 0x7f800001"},
        {1, 0x7f800000u, 0x7f800000u, 0x7f800001u, "vsub(inf, inf) is 0x7f800001"},
        {2, 0x00000000u, 0x7f800000u, 0x7f800001u, "vmul(+0, +inf) is 0x7f800001"},
        {2, 0x00000000u, 0xff800000u, 0xff800001u, "vmul(+0, -inf) is 0xff800001"},
        {2, 0xffc00022u, 0x3f800000u, 0xff800001u, "vmul(-qNaN, 1) takes the XOR of the signs"},
        {2, 0x00000001u, 0x3f800000u, 0x00000000u, "vmul(dmin, 1) = +0"},
        {3, 0x3f800000u, 0x00000000u, 0x7f800000u, "vdiv(1, +0) = +inf"},
        {3, 0x00000000u, 0x00000000u, 0x7f800001u, "vdiv(0, 0) = 0x7f800001"},
        {3, 0x3f800000u, 0x00000001u, 0x7f800000u, "vdiv(1, dmin): a denormal divisor is zero"},
        {3, 0x00000001u, 0x3f800000u, 0x00000000u, "vdiv(dmin, 1) = +0"},
        {3, 0x3f800000u, 0x7f000000u, 0x00000000u, "vdiv(1, 2^127) underflows to +0"},
        {4, 0x7fc00011u, 0x3f800000u, 0x7f800001u, "vscl(NaN, 1) matches vmul"},
        {3, 0x80000000u, 0x00000000u, 0xff800001u, "vdiv(-0, +0) takes the XOR of the signs"},
        {3, 0x3f800000u, 0xffc00022u, 0xff800001u, "vdiv(1, -qNaN) takes the XOR of the signs"},
        {3, 0xff800000u, 0x7f800000u, 0xff800001u, "vdiv(-inf, +inf) takes the XOR of the signs"},
        {3, 0xffc00022u, 0x3f800000u, 0xff800001u, "vdiv(-qNaN, 1) takes the XOR of the signs"},
        /* Derived from the rule, not console cells: the grid reaches no denormal result of
         * vadd, vsub or vmul, so these pin the output flush that vdiv's cells imply. */
        {0, 0x00c00000u, 0x80800000u, 0x00000000u, "derived: vadd of two normals flushes a denormal result"},
        {1, 0x00c00000u, 0x00800000u, 0x00000000u, "derived: vsub of two normals flushes a denormal result"},
        {2, 0x20000000u, 0x1f800000u, 0x00000000u, "derived: vmul of 2^-63 and 2^-64 flushes 2^-127"},
    };
    for (unsigned k = 0; k < sizeof(cells) / sizeof(cells[0]); k++) {
        char name[32];
        snprintf(name, sizeof(name), "arith-%s-s", ar_opname[cells[k].op]);
        const int c = find_overlap_diff_case(name);
        if (c < 0) { bad = 1; continue; }
        const uint32_t w = overlap_diff_cases[c].w;
        uint8_t si[1], ti[1], di[1];
        CpuState aot, interp;
        setup_identity_compute(&aot);
        vreg_idx((int)((w >> 8) & 0x7fu), 1, si);
        vreg_idx((int)((w >> 16) & 0x7fu), 1, ti);
        vreg_idx((int)(w & 0x7fu), 1, di);
        aot.vi[si[0]] = cells[k].a;
        aot.vi[ti[0]] = cells[k].b;
        interp = aot;
        overlap_diff_run_codegen(&aot, c);
        const int kind = sr_vfpu_interp(&interp, w);
        g_checks++;
        if (kind != SR_VFPU_COMPUTE || aot.vi[di[0]] != cells[k].want ||
            interp.vi[di[0]] != cells[k].want) {
            g_failures++;
            bad = 1;
            fprintf(stderr, "FAIL: %s: psp=0x%08x aot=0x%08x interp=0x%08x\n", cells[k].what,
                    cells[k].want, aot.vi[di[0]], interp.vi[di[0]]);
        }
    }
    return bad;
}

/* PSP-VFPU-BASICARITH-001 (same probe as above): vmov, vabs and vneg are bitwise (NaN payloads, denormals
 * and -0 pass unchanged; vabs clears bit 31, vneg flips it), and vzero, vone and vidt write only the
 * lanes of the width (vidt.s wrote lane 0 = 1.0 without a fault; vidt.p = (1, 0); vidt.q =
 * (1, 0, 0, 0) for destination row 0), leaving the other lanes alone. */
static int check_vfpu_unary_arith_measured(void) {
    static const char *const names[6] = {"vmov", "vabs", "vneg", "vidt", "vzero", "vone"};
    static const char suffix[3] = {'s', 'p', 'q'};
    static const int sizes[3] = {1, 2, 4};
    int bad = 0, reported = 0;
    for (int op = 0; op < 6; op++) {
        for (int f = 0; f < 3; f++) {
            char name[32];
            snprintf(name, sizeof(name), "arith-%s-%c", names[op], suffix[f]);
            const int c = find_overlap_diff_case(name);
            CHECK(c >= 0, "unary basic-arith word is in the overlap-diff header");
            if (c < 0) { bad = 1; continue; }
            const uint32_t w = overlap_diff_cases[c].w;
            const int n = sizes[f];
            for (int i = 0; i < 20; i++) {
                uint8_t si[4], di[4];
                uint32_t want[4];
                CpuState aot, interp;
                setup_identity_compute(&aot);
                for (int k = 0; k < 128; k++) aot.vi[k] = 0x7a5a5a00u + (uint32_t)k;
                vreg_idx((int)((w >> 8) & 0x7fu), n, si);
                vreg_idx((int)(w & 0x7fu), n, di);
                for (int k = 0; k < n; k++) {
                    const uint32_t x = ar_ops[(i + k) % 20];
                    aot.vi[si[k]] = x;
                    want[k] = op == 0 ? x : op == 1 ? (x & 0x7fffffffu) : op == 2 ? (x ^ 0x80000000u)
                            : op == 3 ? (k == 0 ? 0x3f800000u : 0u) : op == 4 ? 0u : 0x3f800000u;
                }
                interp = aot;
                overlap_diff_run_codegen(&aot, c);
                const int kind = sr_vfpu_interp(&interp, w);
                int ok = kind == SR_VFPU_COMPUTE && memcmp(aot.vi, interp.vi, sizeof(aot.vi)) == 0;
                for (int k = 0; k < n; k++)
                    ok &= aot.vi[di[k]] == want[k] && interp.vi[di[k]] == want[k];
                g_checks++;
                if (!ok) {
                    g_failures++;
                    bad = 1;
                    if (reported++ < 12)
                        fprintf(stderr, "FAIL: %s in=0x%08x psp=0x%08x aot=0x%08x interp=0x%08x kind=%d\n",
                                name, ar_ops[i], want[0], aot.vi[di[0]], interp.vi[di[0]], kind);
                }
            }
        }
    }
    return bad;
}

/* Failing before: D-prefix saturation kept -0.0 under sat=1 ([0,1]); the clamp tested x < 0.0,
 * which -0.0 is not. PPSSPP's ApplyPrefixD (vfpu_clamp, Core/MIPS/MIPSVFPUUtils.h at
 * 94b9086a9ef30e87c6b6774ab198c2babba40d4e) gives +0.0 there and keeps -0.0 under sat=3
 * ([-1,1]) and NaN under both; PPSSPP-derived, not PSP-measured. vmov.p through the generated
 * code and the interpreter, which share sr_vwrite: lane 0 sat=1, lane 1 sat=3. */
static int check_vfpu_dprefix_saturation_signed_zero(void) {
    static const struct { uint32_t in, want0, want1; } cells[] = {
        {0x80000000u, 0x00000000u, 0x80000000u},   /* -0.0 */
        {0x00000000u, 0x00000000u, 0x00000000u},   /* +0.0 */
        {0x7fc00000u, 0x7fc00000u, 0x7fc00000u},   /* NaN */
        {0xc0000000u, 0x00000000u, 0xbf800000u},   /* -2.0 */
        {0x40000000u, 0x3f800000u, 0x3f800000u},   /* 2.0 */
        {0x3f000000u, 0x3f000000u, 0x3f000000u},   /* 0.5 */
    };
    int bad = 0;
    const int c = find_overlap_diff_case("arith-vmov-p");
    CHECK(c >= 0, "vmov.p word is in the overlap-diff header");
    if (c < 0) return 1;
    const uint32_t w = overlap_diff_cases[c].w;
    uint8_t si[4], di[4];
    vreg_idx((int)((w >> 8) & 0x7fu), 2, si);
    vreg_idx((int)(w & 0x7fu), 2, di);
    for (size_t i = 0; i < sizeof cells / sizeof cells[0]; i++) {
        CpuState aot, interp;
        setup_identity_compute(&aot);
        aot.vfpuCtrl[2] = 0x1u | (0x3u << 2);   /* lane 0 sat=1, lane 1 sat=3 */
        aot.vi[si[0]] = cells[i].in;
        aot.vi[si[1]] = cells[i].in;
        interp = aot;
        overlap_diff_run_codegen(&aot, c);
        const int kind = sr_vfpu_interp(&interp, w);
        const int ok = kind == SR_VFPU_COMPUTE &&
                       aot.vi[di[0]] == cells[i].want0 && aot.vi[di[1]] == cells[i].want1 &&
                       interp.vi[di[0]] == cells[i].want0 && interp.vi[di[1]] == cells[i].want1;
        g_checks++;
        if (!ok) {
            g_failures++;
            bad = 1;
            fprintf(stderr, "FAIL: vmov.p D-prefix saturation in=0x%08x want=0x%08x/0x%08x "
                    "aot=0x%08x/0x%08x interp=0x%08x/0x%08x kind=%d\n",
                    cells[i].in, cells[i].want0, cells[i].want1, aot.vi[di[0]], aot.vi[di[1]],
                    interp.vi[di[0]], interp.vi[di[1]], kind);
        }
    }
    return bad;
}

/* vmscl.q (0xf2018488): each lane is a vmul lane. PSP-VFPU-WIDEDOT-001 and PSP-VFPU-ROUNDSEP-001 (PSP-3000, 2026-11-08 and
 * 2026-11-09, issue #326, probe cases vfpu-wide-dot-matrix and vfpu-round-sep): a NaN operand or
 * 0 * Inf gives 0x7f800001 with the XOR of the operand signs, and an inexact product rounds to
 * nearest: 0x3fc00001 * 0x3fc00001 is 0x40100002, not the truncated 0x40100001. The scalar is the
 * vt register, the matrix is at matrix 1, the result at matrix 2. */
static int check_vmscl_measured(void) {
    static const struct { uint32_t m, scalar, want; } cells[] = {
        {0x3f800000u, 0x7fc00011u, 0x7f800001u}, {0xc0400000u, 0x7fc00011u, 0xff800001u},
        {0x3f800000u, 0xffc00022u, 0xff800001u}, {0xc0400000u, 0xffc00022u, 0x7f800001u},
        {0x3fc00001u, 0x3fc00001u, 0x40100002u}, {0xbfc00001u, 0x3fc00001u, 0xc0100002u},
        {0x3fc00001u, 0xbfc00001u, 0xc0100002u}, {0xbfc00001u, 0xbfc00001u, 0x40100002u},
        {0x3f800001u, 0x3f800001u, 0x3f800002u}, {0x3fc00003u, 0x3fc00001u, 0x40100003u},
    };
    int bad = 0;
    const int c = find_overlap_diff_case("arith-vmscl-q");
    CHECK(c >= 0, "arith-vmscl-q word is in the overlap-diff header");
    if (c < 0) return 1;
    const uint32_t w = overlap_diff_cases[c].w;
    for (unsigned k = 0; k < sizeof(cells) / sizeof(cells[0]); k++) {
        uint8_t ti[1];
        CpuState aot, interp;
        setup_identity_compute(&aot);
        vreg_idx((int)((w >> 16) & 0x7fu), 1, ti);
        aot.vi[16] = cells[k].m;
        aot.vi[ti[0]] = cells[k].scalar;
        interp = aot;
        overlap_diff_run_codegen(&aot, c);
        const int kind = sr_vfpu_interp(&interp, w);
        g_checks++;
        if (kind != SR_VFPU_COMPUTE || aot.vi[32] != cells[k].want || interp.vi[32] != cells[k].want) {
            g_failures++;
            bad = 1;
            fprintf(stderr, "FAIL: vmscl 0x%08x * 0x%08x: psp=0x%08x aot=0x%08x interp=0x%08x\n", cells[k].m,
                    cells[k].scalar, cells[k].want, aot.vi[32], interp.vi[32]);
        }
    }
    return bad;
}

enum { MEASURED_NAN_SENTINEL = 0x7a5a5a5a };

/* Compare the emitted body and interpreter independently with the probe's expected destination,
 * unchanged register words outside that destination, and the consumed prefix state. */
static int measured_nan_word_cell(const char *name, int n, const uint32_t *sv, const uint32_t *tv,
                                  const uint32_t *want, uint32_t dprefix) {
    const int c = find_overlap_diff_case(name);
    CHECK(c >= 0, "vocp/vcrs/vfim probe word is in the overlap-diff header");
    if (c < 0) return 1;
    const uint32_t w = overlap_diff_cases[c].w;
    const int vfim = (w >> 26) == 0x37u;
    uint8_t si[4], ti[4], di[4];
    CpuState aot;
    setup_identity_compute(&aot);
    aot.vfpuCtrl[3] = 0x3fu;
    for (int i = 0; i < 128; i++) aot.vi[i] = MEASURED_NAN_SENTINEL;
    vreg_idx((int)(vfim ? (w >> 16) & 0x7fu : w & 0x7fu), n, di);
    vreg_idx((int)((w >> 8) & 0x7fu), n, si);
    vreg_idx((int)((w >> 16) & 0x7fu), n, ti);
    for (int k = 0; k < n && sv; k++) aot.vi[si[k]] = sv[k];
    for (int k = 0; k < n && tv; k++) aot.vi[ti[k]] = tv[k];
    CpuState expected = aot;
    for (int k = 0; k < n; k++) expected.vi[di[k]] = want[k];
    aot.vfpuCtrl[2] = dprefix;
    CpuState interp = aot;
    overlap_diff_run_codegen(&aot, c);
    const int kind = sr_vfpu_interp(&interp, w);
    const bool registers_ok = memcmp(aot.vi, expected.vi, sizeof(aot.vi)) == 0 &&
                              memcmp(interp.vi, expected.vi, sizeof(interp.vi)) == 0;
    const bool controls_ok = memcmp(aot.vfpuCtrl, expected.vfpuCtrl, sizeof(aot.vfpuCtrl)) == 0 &&
                             memcmp(interp.vfpuCtrl, expected.vfpuCtrl, sizeof(interp.vfpuCtrl)) == 0;
    const bool ok = kind == SR_VFPU_COMPUTE && registers_ok && controls_ok;
    g_checks++;
    if (!ok) {
        g_failures++;
        fprintf(stderr, "FAIL: %s (kind=%d dprefix=%03x registers_ok=%d controls_ok=%d)",
                name, kind, dprefix, (int)registers_ok, (int)controls_ok);
        for (int k = 0; k < n; k++)
            fprintf(stderr, " | src=0x%08x psp=0x%08x aot=0x%08x interp=0x%08x", sv ? sv[k] : w & 0xffffu,
                    want[k], aot.vi[di[k]], interp.vi[di[k]]);
        fputc('\n', stderr);
    }
    return !ok;
}

/* vocp and vcrs.t at identity prefixes against the words a PSP returned, from
 * PSP-VFPU-WIDEROPS-001 (PSP-3000, 2026-11-10, issue #326; docs/HARDWARE_ORACLE.md) and
 * pspautotests e37443a6 tests/cpu/vfpu/specials.expected, nan_gen.expected and
 * signed_zero.expected (recorded on a PSP). pspautotests ran vocp.q C000, C100 and
 * vcrs.t C000, C100, C200; its cells run here through the probe words, whose lane rule does not
 * depend on the registers. vocp of any NaN is 0x7f800001; a vcrs.t lane is a vmul lane (0 * inf
 * and a NaN operand give 0x7f800001, a denormal operand is a zero). */
static int check_vocp_vcrs_measured(void) {
    /* WIDEROPS-001: the 20 specials in order and 1 - x of each. */
    static const uint32_t specials[20] = {
        0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x3f800000u, 0xbf800000u, 0x3f000000u,
        0xbf000000u, 0x40000000u, 0xc0000000u, 0x00800000u, 0x80800000u, 0x7f000000u, 0xff000000u,
        0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00000u, 0x7f800001u, 0xff800001u,
    };
    static const uint32_t ocp[20] = {
        0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x40000000u, 0x3f000000u,
        0x3fc00000u, 0xbf800000u, 0x40400000u, 0x3f800000u, 0x3f800000u, 0xff000000u, 0x7f000000u,
        0xff800000u, 0x7f800000u, 0x7f800001u, 0x7f800001u, 0x7f800001u, 0x7f800001u,
    };
    /* specials.expected: vocp.q of two vectors with a NaN lane. */
    static const uint32_t ocp_q[2][2][4] = {
        {{0x7fbfffffu, 0x3f800000u, 0xbf800000u, 0xffbfffffu}, {0x7f800001u, 0x00000000u, 0x40000000u, 0x7f800001u}},
        {{0x40400000u, 0x7fbfffffu, 0x3f800000u, 0x40000000u}, {0xc0000000u, 0x7f800001u, 0x00000000u, 0xbf800000u}},
    };
    /* vcrs.t (a1 b2, a2 b0, a0 b1). WIDEROPS-001: (1e8, 1, -1e8) x (0.75, 4, -1.5), then a0
     * replaced by 0x7fc00011, +inf and 0x00000001; nan_gen.expected: (inf, inf, inf) x 0;
     * signed_zero.expected: seven signed-zero cases and a finite control. */
    static const uint32_t crs[13][3][3] = {
        {{0x4cbebc20u, 0x3f800000u, 0xccbebc20u}, {0x3f400000u, 0x40800000u, 0xbfc00000u},
         {0xbfc00000u, 0xcc8f0d18u, 0x4dbebc20u}},
        {{0x7fc00011u, 0x3f800000u, 0xccbebc20u}, {0x3f400000u, 0x40800000u, 0xbfc00000u},
         {0xbfc00000u, 0xcc8f0d18u, 0x7f800001u}},
        {{0x7f800000u, 0x3f800000u, 0xccbebc20u}, {0x3f400000u, 0x40800000u, 0xbfc00000u},
         {0xbfc00000u, 0xcc8f0d18u, 0x7f800000u}},
        {{0x00000001u, 0x3f800000u, 0xccbebc20u}, {0x3f400000u, 0x40800000u, 0xbfc00000u},
         {0xbfc00000u, 0xcc8f0d18u, 0x00000000u}},
        {{0x7f800000u, 0x7f800000u, 0x7f800000u}, {0x00000000u, 0x00000000u, 0x00000000u},
         {0x7f800001u, 0x7f800001u, 0x7f800001u}},
        {{0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x80000000u, 0x80000000u, 0x80000000u},
         {0x80000000u, 0x80000000u, 0x80000000u}},
        {{0xbf800000u, 0xbf800000u, 0xbf800000u}, {0x00000000u, 0x00000000u, 0x00000000u},
         {0x80000000u, 0x80000000u, 0x80000000u}},
        {{0x80000000u, 0x80000000u, 0x80000000u}, {0x80000000u, 0x80000000u, 0x80000000u},
         {0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x00000000u, 0x80000000u, 0x80000000u},
         {0x80000000u, 0x00000000u, 0x80000000u}},
        {{0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x80000000u, 0x00000000u, 0x80000000u},
         {0x80000000u, 0x80000000u, 0x00000000u}},
        {{0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x80000000u, 0x80000000u, 0x00000000u},
         {0x00000000u, 0x80000000u, 0x80000000u}},
        {{0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x80000000u, 0x80000000u, 0x80000000u},
         {0x80000000u, 0x80000000u, 0x80000000u}},
        {{0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f800000u, 0xbf800000u, 0x3f800000u},
         {0x3f800000u, 0x3f800000u, 0xbf800000u}},
    };
    int bad = 0;
    for (int i = 0; i < 20; i++) bad |= measured_nan_word_cell("wo-vocp-s", 1, &specials[i], NULL, &ocp[i], 0u);
    for (int i = 0; i < 20; i += 4) bad |= measured_nan_word_cell("wo-vocp-q", 4, &specials[i], NULL, &ocp[i], 0u);
    for (int i = 0; i < 2; i++) bad |= measured_nan_word_cell("wo-vocp-q", 4, ocp_q[i][0], NULL, ocp_q[i][1], 0u);
    for (int i = 0; i < 13; i++) bad |= measured_nan_word_cell("wo-vcrs-t", 3, crs[i][0], crs[i][1], crs[i][2], 0u);
    return bad;
}

/* Pinned pspautotests e37443a6 vfim.expected words for S000 and project PSP-VFPU-PREFIX-001
 * PSP-3000 results for S200 with and without a pending D prefix. */
static int check_vfim_measured(void) {
    /* The half and the word. */
    static const uint32_t fim_s000[14][2] = {
        {0x0000u, 0x00000000u}, {0x8000u, 0x80000000u}, {0x0001u, 0x00000000u}, {0x0090u, 0x00000000u},
        {0x03ffu, 0x00000000u}, {0x8090u, 0x80000000u}, {0x0400u, 0x38800000u}, {0x3c00u, 0x3f800000u},
        {0x7bffu, 0x477fe000u}, {0x7c00u, 0x7f800000u}, {0xfc00u, 0xff800000u}, {0x7c01u, 0x7f800001u},
        {0x7e00u, 0x7f800200u}, {0xfdffu, 0xff8001ffu},
    };
    static const uint32_t fim_s200[8][2] = {
        {0x0000u, 0x00000000u}, {0x3c00u, 0x3f800000u}, {0xc000u, 0xc0000000u}, {0x7c00u, 0x7f800000u},
        {0x7c01u, 0x7f800001u}, {0x8000u, 0x80000000u}, {0x0400u, 0x38800000u}, {0x7bffu, 0x477fe000u},
    };
    int bad = 0;
    for (int i = 0; i < 14; i++) {
        char name[32];
        snprintf(name, sizeof(name), "vfim-s000-%04x", (unsigned)fim_s000[i][0]);
        bad |= measured_nan_word_cell(name, 1, NULL, NULL, &fim_s000[i][1], 0u);
    }
    for (int i = 0; i < 8; i++) {
        char name[32];
        snprintf(name, sizeof(name), "vfim-s200-%04x", (unsigned)fim_s200[i][0]);
        bad |= measured_nan_word_cell(name, 1, NULL, NULL, &fim_s200[i][1], 0u);
    }
    static const struct { uint32_t half, dprefix, want; } d_cells[] = {
        {0xc000u, 0x001u, 0x00000000u}, {0x8000u, 0x001u, 0x00000000u},
        {0x7c00u, 0x001u, 0x3f800000u}, {0x7bffu, 0x001u, 0x3f800000u},
        {0x7c01u, 0x001u, 0x7f800001u}, {0xc000u, 0x003u, 0xbf800000u},
        {0x8000u, 0x003u, 0x80000000u}, {0x7c01u, 0x003u, 0x7f800001u},
        {0x3c00u, 0x100u, MEASURED_NAN_SENTINEL},
    };
    for (size_t i = 0; i < sizeof(d_cells) / sizeof(d_cells[0]); i++) {
        char name[32];
        snprintf(name, sizeof(name), "vfim-s200-%04x", (unsigned)d_cells[i].half);
        bad |= measured_nan_word_cell(name, 1, NULL, NULL, &d_cells[i].want, d_cells[i].dprefix);
    }
    return bad;
}

/* PSP-VFPU-VUS2I-001 (PSP-3000, 2026-11-08, issue #326, probe case vfpu-vus2i):
 * vus2i.s/.p (half << 15) and vs2i.s/.p
 * (half << 16) over twelve source words, identity prefixes. The low half goes to the even
 * output lane; .p is two .s results in order. Both lanes run the probe's own words. */
static int check_vus2i_vs2i_measured_words(void) {
    static const uint32_t src[12] = {
        0x00000001u, 0x00008000u, 0x0000ffffu, 0xffff0000u, 0x80000000u, 0x7fff8001u,
        0xffff0001u, 0x12345678u, 0xffffffffu, 0x00010000u, 0x80008000u, 0x00000000u};
    static const uint32_t us2i[12][2] = {
        {0x00008000u, 0}, {0x40000000u, 0}, {0x7fff8000u, 0}, {0, 0x7fff8000u},
        {0, 0x40000000u}, {0x40008000u, 0x3fff8000u}, {0x00008000u, 0x7fff8000u},
        {0x2b3c0000u, 0x091a0000u}, {0x7fff8000u, 0x7fff8000u}, {0, 0x00008000u},
        {0x40000000u, 0x40000000u}, {0, 0}};
    static const uint32_t s2i[12][2] = {
        {0x00010000u, 0}, {0x80000000u, 0}, {0xffff0000u, 0}, {0, 0xffff0000u},
        {0, 0x80000000u}, {0x80010000u, 0x7fff0000u}, {0x00010000u, 0xffff0000u},
        {0x56780000u, 0x12340000u}, {0xffff0000u, 0xffff0000u}, {0, 0x00010000u},
        {0x80000000u, 0x80000000u}, {0, 0}};
    static const char *const names[4] = {"vus2i-s-measured", "vus2i-p-measured",
                                         "vs2i-s-measured", "vs2i-p-measured"};
    int bad = 0;
    for (int f = 0; f < 4; f++) {
        const int c = find_overlap_diff_case(names[f]);
        CHECK(c >= 0, "measured vus2i/vs2i word is in the overlap-diff header");
        if (c < 0) { bad = 1; continue; }
        const uint32_t w = overlap_diff_cases[c].w;
        const int n = (f & 1) + 1;
        const uint32_t (*want)[2] = f < 2 ? us2i : s2i;
        for (int k = 0; k < 12; k++) {
            uint8_t si[4], di[4];
            CpuState aot, interp;
            setup_identity_compute(&aot);
            for (int i = 0; i < 128; i++) aot.vi[i] = 0x7a5a5a00u + (uint32_t)i;
            vreg_idx((int)((w >> 8) & 0x7fu), n, si);
            vreg_idx((int)(w & 0x7fu), 2 * n, di);
            /* .p takes the pair (src[k], src[(k + 1) % 12]), the .s result of each in order. */
            const uint32_t pair[2] = {src[k], src[(k + 1) % 12]};
            for (int i = 0; i < n; i++) aot.vi[si[i]] = pair[i];
            interp = aot;
            overlap_diff_run_codegen(&aot, c);
            const int kind = sr_vfpu_interp(&interp, w);
            int ok = kind == SR_VFPU_COMPUTE;
            for (int i = 0; i < n; i++)
                for (int h = 0; h < 2; h++) {
                    const uint32_t exp = want[i == 0 ? k : (k + 1) % 12][h];
                    ok &= aot.vi[di[2 * i + h]] == exp && interp.vi[di[2 * i + h]] == exp;
                }
            ok &= memcmp(aot.vi, interp.vi, sizeof(aot.vi)) == 0;
            g_checks++;
            if (!ok) {
                g_failures++;
                bad = 1;
                fprintf(stderr, "FAIL: %s src=0x%08x kind=%d\n", names[f], pair[0], kind);
            }
        }
    }
    return bad;
}

/* PSP-VFPU-RESERVED-001, vus2i-t-p0: exact word, registers and identity prefixes. */
static int check_vus2i_t_measured(void) {
    const uint32_t word = 0xd03a8008u;
    static const uint32_t source[8] = {
        0x80017fffu, 0x0000ffffu, 0x12345678u, 0xfedcba98u,
        0x11112222u, 0x33334444u, 0x55556666u, 0x77778888u,
    };
    static const uint32_t destination[4] = {0x3fff8000u, 0x40008000u, 0x7fff8000u, 0u};
    int generated_case = -1;
    for (int i = 0; i < SWEEP_NCASES; i++) {
        if (sweep_cases[i].w == word) {
            generated_case = i;
            break;
        }
    }
    CHECK(generated_case >= 0, "measured vus2i.t word is in the generated sweep");
    if (generated_case < 0) return 1;

    CpuState before;
    setup_identity_compute(&before);
    before.vfpuCtrl[3] = 0x15u;
    for (int i = 0; i < 128; i++) before.vi[i] = 0x7a5a5a5au;
    memcpy(before.vi, source, sizeof source);
    CpuState want = before, aot = before, interp = before;
    memcpy(&want.vi[32], destination, sizeof destination);

    int bad = 0;
    sweep_run_codegen(&aot, generated_case);
    CHECKB(bad, !sweep_stopped && memcmp(aot.vi, want.vi, sizeof want.vi) == 0,
           "vus2i.t AOT writes the published C200 quartet only");
    CHECKB(bad, sr_vfpu_interp(&interp, word) == SR_VFPU_COMPUTE &&
                 memcmp(interp.vi, want.vi, sizeof want.vi) == 0,
           "vus2i.t interpreter writes the published C200 quartet only");

    static const uint32_t nonidentity[3] = {0xf00e4u, 0x1bu, 0x100u};
    for (unsigned i = 0u; i < 3u; i++) {
        CpuState prefixed = before;
        prefixed.vfpuCtrl[i] = nonidentity[i];
        aot = interp = prefixed;
        sweep_run_codegen(&aot, generated_case);
        CHECKB(bad, sweep_stopped && memcmp(aot.vi, prefixed.vi, sizeof prefixed.vi) == 0 &&
                     memcmp(aot.vfpuCtrl, prefixed.vfpuCtrl, sizeof prefixed.vfpuCtrl) == 0,
               "vus2i.t AOT stops before modifying registers or prefixes");
        CHECKB(bad, sr_vfpu_interp(&interp, word) == SR_VFPU_OTHER &&
                     memcmp(&interp, &prefixed, sizeof prefixed) == 0,
               "vus2i.t interpreter refuses each nonidentity prefix without changing state");
    }

    static const uint32_t refused[] = {0xd03a8108u, 0xd03a8009u, 0xd03a8088u};
    for (size_t i = 0u; i < sizeof refused / sizeof refused[0]; i++) {
        interp = before;
        CHECKB(bad, sr_vfpu_interp(&interp, refused[i]) == SR_VFPU_OTHER &&
                     memcmp(&interp, &before, sizeof before) == 0,
               "other vus2i.t operands and vus2i.q still refuse without changing state");
    }
    return bad;
}

/* RCX0-7 image of a random-unit state as probe_hle_issues.c writes it: Ck split into
 * the low halves of RCXk and RCX(k+4), carry nibble k in bits 16-19 of RCXk, 0x3f8 above. */
static void vrndi_probe_image(uint32_t *rcx, const uint32_t c[4], uint32_t carry) {
    for (unsigned k = 0; k < 8u; k++) {
        const uint32_t half = (c[k & 3u] >> (k < 4u ? 0u : 16u)) & 0xffffu;
        rcx[k] = 0x3f800000u | (((carry >> (4u * k)) & 0xfu) << 16) | half;
    }
}

/* Run one vrndi.s word in the AOT lane (overlap-diff case c, skipped when c < 0) and the
 * interpreter from `before`; both must end in `want`. */
static int vrndi_lanes_match(int c, uint32_t w, int lane, const CpuState *before,
                             const CpuState *want, const char *what) {
    CpuState aot = *before, interp = *before;
    const int kind = sr_vfpu_interp(&interp, w);
    int ok = kind == SR_VFPU_COMPUTE && memcmp(interp.vi, want->vi, sizeof(want->vi)) == 0 &&
             memcmp(interp.vfpuCtrl, want->vfpuCtrl, sizeof(want->vfpuCtrl)) == 0;
    if (c >= 0) {
        overlap_diff_run_codegen(&aot, c);
        ok &= memcmp(aot.vi, want->vi, sizeof(want->vi)) == 0 &&
              memcmp(aot.vfpuCtrl, want->vfpuCtrl, sizeof(want->vfpuCtrl)) == 0;
    }
    g_checks++;
    if (!ok) {
        g_failures++;
        fprintf(stderr, "FAIL: vrndi.s 0x%08x %s kind=%d value aot=0x%08x interp=0x%08x "
                "want=0x%08x; RCX0 aot=0x%08x interp=0x%08x want=0x%08x\n", w, what, kind,
                aot.vi[lane], interp.vi[lane], want->vi[lane], aot.vfpuCtrl[8],
                interp.vfpuCtrl[8], want->vfpuCtrl[8]);
    }
    return !ok;
}

static int check_vrndi_rule_cells(void) {
    /* vrndi.s, issue #326. docs/HARDWARE_ORACLE.md (PSP-HLE-ISSUES-001, PSP-3000, 6.61,
     * 2026-10-24, probe case hle-issues-batch, not acceptance-eligible) records the step
     * rule that reproduces all 1792 rcar/rcbig rows: one vrndi.s S000 from RCX states the
     * probe wrote (C0 0x2468ace0, C1 0x13579bdf, C2/C3/carry from its grids). The raw rows
     * stay private, so these cells are that rule applied to twelve of the probe's own
     * states (carry-out 0, 1 and 2; carries in all eight nibbles), computed outside the
     * runtime: the drawn word and RCX0-7 after the step. Both lanes run each word -- the
     * AOT body tools/codegen.py emits (via the overlap-diff header) and the production
     * interpreter -- into S000 (the probe word) and S323. Only the destination lane and
     * RCX0-7 change; VFPU_CC and the prefixes are left. Before the step was implemented,
     * the AOT raised Unsupported and the interpreter answered SR_VFPU_OTHER. */
    static const uint32_t c2s[8] = {0x00000000u, 0x00000001u, 0x7fffffffu, 0x80000000u,
                                    0xfffffffeu, 0xffffffffu, 0x907f6e50u, 0x5a5a5a5au};
    static const uint32_t c3s[8] = {0x00000000u, 0x00000001u, 0x7fffffffu, 0x80000000u,
                                    0xc0000000u, 0xffffffffu, 0xc4d5e6d8u, 0x89abcdefu};
    static const uint32_t carries[2][7] = {
        {0x0u, 0x1u, 0x2u, 0x3u, 0xfu, 0x10u, 0xffffu},
        {0x00010000u, 0x40000000u, 0x7fff0000u, 0x80000000u, 0x12345678u, 0xfffffffcu,
         0xffffffffu},
    };
    static const struct {
        const char *name;
        unsigned i, j, k, big;
        uint32_t value, after[8];
    } cells[] = {
        {"rcar-0-0-0", 0u, 0u, 0u, 0u, 0x0b27424au,
         {0x3f80cf61u, 0x3f8072e9u, 0x3f800000u, 0x3f800000u, 0x3f802579u, 0x3f80e5adu,
          0x3f800000u, 0x3f800000u}},
        {"rcar-1-1-1", 1u, 1u, 1u, 0u, 0x0b27424eu,
         {0x3f80cf61u, 0x3f8072e9u, 0x3f800001u, 0x3f800004u, 0x3f802579u, 0x3f80e5adu,
          0x3f800000u, 0x3f800000u}},
        {"rcar-2-3-6", 2u, 3u, 6u, 0u, 0x8b284248u,
         {0x3f80cf61u, 0x3f8072e9u, 0x3f800000u, 0x3f80fffeu, 0x3f802579u, 0x3f80e5adu,
          0x3f808000u, 0x3f808000u}},
        {"rcar-5-5-6 (carry out 1)", 5u, 5u, 6u, 0u, 0x0b284246u,
         {0x3f81cf61u, 0x3f8072e9u, 0x3f80ffffu, 0x3f80fffcu, 0x3f802579u, 0x3f80e5adu,
          0x3f80ffffu, 0x3f800000u}},
        {"rcar-3-4-4", 3u, 4u, 4u, 0u, 0x0b274259u,
         {0x3f80cf61u, 0x3f8072e9u, 0x3f800000u, 0x3f80000fu, 0x3f802579u, 0x3f80e5adu,
          0x3f80c000u, 0x3f800000u}},
        {"rcar-6-7-5", 6u, 7u, 5u, 0u, 0xaefe4c88u,
         {0x3f80cf61u, 0x3f8072e9u, 0x3f80cdefu, 0x3f800a3eu, 0x3f802579u, 0x3f80e5adu,
          0x3f8089abu, 0x3f80a3d7u}},
        {"rcbig-0-0-0", 0u, 0u, 0u, 1u, 0x0b28424au,
         {0x3f80cf61u, 0x3f8072e9u, 0x3f800000u, 0x3f800000u, 0x3f802579u, 0x3f80e5adu,
          0x3f800000u, 0x3f800001u}},
        {"rcbig-5-5-6 (carry out 2)", 5u, 5u, 6u, 1u, 0x0b274246u,
         {0x3f82cf61u, 0x3f8072e9u, 0x3f80ffffu, 0x3f80fffcu, 0x3f802579u, 0x3f80e5adu,
          0x3f80ffffu, 0x3f80ffffu}},
        {"rcbig-7-6-4", 7u, 6u, 4u, 1u, 0x0161c0ccu,
         {0x3f80cf61u, 0x3f8072e9u, 0x3f80e6d8u, 0x3f807e82u, 0x3f802579u, 0x3f80e5adu,
          0x3f80c4d5u, 0x3f80f63au}},
        {"rcbig-4-2-5 (carry out 2)", 4u, 2u, 5u, 1u, 0x0b274242u,
         {0x3f82cf61u, 0x3f8072e9u, 0x3f80ffffu, 0x3f80fff8u, 0x3f802579u, 0x3f80e5adu,
          0x3f807fffu, 0x3f80ffffu}},
        {"rcbig-3-3-3 (carry nibble 7)", 3u, 3u, 3u, 1u, 0x0b27424au,
         {0x3f81cf61u, 0x3f8072e9u, 0x3f800000u, 0x3f800000u, 0x3f802579u, 0x3f80e5adu,
          0x3f808000u, 0x3f800000u}},
        {"rcbig-2-7-1", 2u, 7u, 1u, 1u, 0xde7ede27u,
         {0x3f81cf61u, 0x3f8072e9u, 0x3f80cdefu, 0x3f809bddu, 0x3f802579u, 0x3f80e5adu,
          0x3f8089abu, 0x3f80d357u}},
    };
    /* Six draws in a row from the measured thread-entry RCX (sr_vfpu_thread_ctrl_init),
     * the same rule applied again to each state it leaves. */
    static const uint32_t seq[6] = {0x00094e24u, 0x245a1029u, 0xecf210c2u,
                                    0x91abc47bu, 0xcad33038u, 0x149d0e36u};
    static const uint32_t seq_rcx[8] = {0x3f8094b3u, 0x3f807323u, 0x3f8002a4u, 0x3f800660u,
                                        0x3f80e3ccu, 0x3f8030d0u, 0x3f800000u, 0x3f800000u};
    static const char *const forms[] = {"vrndi-s-issues", "vrndi-s-s323"};
    int bad = 0;
    for (size_t f = 0; f < sizeof(forms) / sizeof(forms[0]); f++) {
        const int c = find_overlap_diff_case(forms[f]);
        CHECKB(bad, c >= 0, "vrndi.s word is in the overlap-diff header (AOT emits it)");
        const uint32_t w = c >= 0 ? overlap_diff_cases[c].w : (f == 0 ? 0xd0210000u : 0xd021006eu);
        uint8_t di[1];
        vreg_idx((int)(w & 0x7fu), 1, di);
        for (size_t p = 0; p < sizeof(cells) / sizeof(cells[0]); p++) {
            CpuState before, want;
            const uint32_t cs[4] = {0x2468ace0u, 0x13579bdfu, c2s[cells[p].i], c3s[cells[p].j]};
            setup_identity_compute(&before);
            for (int i = 0; i < 128; i++) before.vi[i] = 0x3f800000u | ((uint32_t)i << 16);
            before.vfpuCtrl[3] = 0x5au; /* VFPU_CC preset: vrndi must leave it */
            vrndi_probe_image(&before.vfpuCtrl[8], cs, carries[cells[p].big][cells[p].k]);
            want = before;
            want.vi[di[0]] = cells[p].value;
            memcpy(&want.vfpuCtrl[8], cells[p].after, sizeof(cells[p].after));
            bad |= vrndi_lanes_match(c, w, di[0], &before, &want, cells[p].name);
        }
        CpuState aot, interp;
        setup_identity_compute(&interp);
        sr_vfpu_thread_ctrl_init(&interp);
        aot = interp;
        int seq_ok = 1;
        for (int d = 0; d < 6; d++) {
            seq_ok &= sr_vfpu_interp(&interp, w) == SR_VFPU_COMPUTE && interp.vi[di[0]] == seq[d];
            if (c >= 0) {
                overlap_diff_run_codegen(&aot, c);
                seq_ok &= aot.vi[di[0]] == seq[d];
            }
        }
        seq_ok &= memcmp(&interp.vfpuCtrl[8], seq_rcx, sizeof(seq_rcx)) == 0;
        if (c >= 0) seq_ok &= memcmp(&aot, &interp, sizeof(aot)) == 0;
        CHECKB(bad, seq_ok, "six vrndi.s draws from the thread-entry RCX follow the rule in both lanes");
    }
    /* PSP-VFPU-PREFIX-002: an S or T prefix changes no draw; D's mask bit keeps the register and the draw is
     * still taken; D's saturation acts on vrndf1/vrndf2 and not on vrndi. */
    static const struct { uint32_t w, pfx[3], kept; } prefixed[] = {
        {0xd0210000u, {0xf00e4u, 0xe4u, 0u}, 0u},    /* vrndi.s, S prefix pending */
        {0xd0210000u, {0xe4u, 0x1bu, 0u}, 0u},       /* vrndi.s, T prefix pending */
        {0xd0210000u, {0xe4u, 0xe4u, 0x100u}, 1u},   /* vrndi.s, D write mask on lane 0 */
        {0xd0210000u, {0xe4u, 0xe4u, 0x1u}, 0u},     /* vrndi.s, D saturation [0, 1] */
        {0xd0220000u, {0xf00e4u, 0xe4u, 0u}, 0u},    /* vrndf1.s, S prefix pending */
        {0xd0230000u, {0xe4u, 0x1bu, 0u}, 0u},       /* vrndf2.s, T prefix pending */
    };
    for (size_t r = 0; r < sizeof(prefixed) / sizeof(prefixed[0]); r++) {
        CpuState s, plain;
        setup_identity_compute(&s);
        sr_vfpu_thread_ctrl_init(&s);
        plain = s;
        for (int i = 0; i < 3; i++) s.vfpuCtrl[i] = prefixed[r].pfx[i];
        const uint32_t before = s.vi[0];
        CHECKB(bad, sr_vfpu_interp(&plain, prefixed[r].w) == SR_VFPU_COMPUTE &&
                        sr_vfpu_interp(&s, prefixed[r].w) == SR_VFPU_COMPUTE && plain.vi[0] != before,
               "a vrnd form under a prefix draws");
        if (prefixed[r].kept) plain.vi[0] = before;
        CHECKB(bad, memcmp(&s, &plain, sizeof(s)) == 0, "a vrnd form under a prefix follows the recorded rule");
    }
    return bad;
}

/* Run the generated C body for the transfer, or the same word in the production interpreter. */
static int run_vfpu_control_transfer(CpuState *s, int aot, const char *name, uint32_t word) {
    if (!aot) return sr_vfpu_interp(s, word) == SR_VFPU_COMPUTE;
    const int c = find_overlap_diff_case(name);
    if (c < 0 || overlap_diff_cases[c].w != word) return 0;
    overlap_diff_run_codegen(s, c);
    return 1;
}

static int mtvc_in_lane(CpuState *s, int aot, int ctrl, uint32_t value) {
    char name[24];
    snprintf(name, sizeof(name), "mtvc-ctrl-%d", 128 + ctrl);
    s->r[5] = value;
    return run_vfpu_control_transfer(s, aot, name, cop2_transfer(7, 5, 128 + ctrl));
}

static int mfvc_in_lane(CpuState *s, int aot, int ctrl, uint32_t *value) {
    char name[24];
    snprintf(name, sizeof(name), "mfvc-ctrl-%d", 128 + ctrl);
    s->r[6] = 0xa5a5a5a5u;
    if (!run_vfpu_control_transfer(s, aot, name, cop2_transfer(3, 6, 128 + ctrl))) return 0;
    *value = s->r[6];
    return 1;
}

static int check_mtvc_control_write_masks(void) {
    /* pspautotests e37443a6 tests/cpu/vfpu/prefix_ctrl.expected (recorded on a PSP), the rows
     * after "written with mtvc": S, T and D prefixes written with mtvc and read back with mfvc.
     * S and T keep bits 0-19 (0xffffffff reads 000fffff, 0xfff00000 reads 0) and D bits 0-11
     * (0xffffffff reads 00000fff, 0xffffff00 reads 00000f00). */
    static const struct { uint32_t wrote[3], reads[3]; } prefix_rows[] = {
        {{0x000f00b1u, 0x0000f40du, 0x00000055u}, {0x000f00b1u, 0x0000f40du, 0x00000055u}},
        {{0xffffffffu, 0xffffffffu, 0xffffffffu}, {0x000fffffu, 0x000fffffu, 0x00000fffu}},
        {{0xfff00000u, 0xfff00000u, 0xffffff00u}, {0x00000000u, 0x00000000u, 0x00000f00u}},
        {{0x000000e4u, 0x000000e4u, 0x00000000u}, {0x000000e4u, 0x000000e4u, 0x00000000u}},
        {{0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u}},
    };
    /* pspautotests e37443a6 tests/cpu/vfpu/vrnd.expected (recorded on a PSP), "state written
     * directly": RCX0-7 written with mtvc, read back with mfvc, then the first vrndi.s draw
     * and RCX0-7 after it. Each register keeps bits 0-19 and reads 0x3f8 in bits 20-31
     * (0x00000001 reads 3f800001, 0xffffffff reads 3f8fffff, 0x12345678 reads 3f845678), and
     * the carry nibbles in bits 16-19 feed the step. */
    static const struct { uint32_t wrote[8], reads[8], draw, after[8]; } rcx_rows[] = {
        {{0x00000001u, 0x00000002u, 0x00000004u, 0x00000008u, 0u, 0u, 0u, 0u},
         {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u,
          0x3f800000u, 0x3f800000u},
         0x00094e24u,
         {0x3f800dceu, 0x3f804042u, 0x3f800008u, 0x3f800014u, 0x3f800001u, 0x3f800008u,
          0x3f800000u, 0x3f800000u}},
        {{0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
          0xffffffffu, 0xffffffffu},
         {0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu, 0x3f8fffffu,
          0x3f8fffffu, 0x3f8fffffu},
         0x0002d24fu,
         {0x3f82f234u, 0x3f80e01fu, 0x3f80ffffu, 0x3f80fffcu, 0x3f80fffeu, 0x3f800003u,
          0x3f80ffffu, 0x3f80ffffu}},
        {{0x3f80abcdu, 0x3f810000u, 0x3f82ffffu, 0x3f830001u, 0x3f840002u, 0x3f850003u,
          0x3f860004u, 0x3f870005u},
         {0x3f80abcdu, 0x3f810000u, 0x3f82ffffu, 0x3f830001u, 0x3f840002u, 0x3f850003u,
          0x3f860004u, 0x3f870005u},
         0xa7725e5cu,
         {0x3f80fc2au, 0x3f803021u, 0x3f800001u, 0x3f803211u, 0x3f80d0a9u, 0x3f806065u,
          0x3f800005u, 0x3f807663u}},
        {{0x12345678u, 0x9abcdef0u, 0x0f0f0f0fu, 0xf0f0f0f0u, 0x00ff00ffu, 0xff00ff00u,
          0x55aa55aau, 0xaa55aa55u},
         {0x3f845678u, 0x3f8cdef0u, 0x3f8f0f0fu, 0x3f80f0f0u, 0x3f8f00ffu, 0x3f80ff00u,
          0x3f8a55aau, 0x3f85aa55u},
         0x9dc4964bu,
         {0x3f815619u, 0x3f803f7fu, 0x3f80f0f0u, 0x3f8000b3u, 0x3f801a54u, 0x3f807f0bu,
          0x3f80aa55u, 0x3f800465u}},
    };
    /* Existing behavior controls: VFPU_CC keeps its mask and $132-$135 keep the full word. */
    static const uint32_t control_reads[] = {0x00000039u, 0x123456f9u, 0x123456f9u,
                                             0x123456f9u, 0x123456f9u};
    static const char *const lane_names[2] = {"interpreter", "generated code"};
    const int vrndi = find_overlap_diff_case("vrndi-s-issues");
    int bad = 0;
    for (int aot = 0; aot < 2; aot++) {
        for (size_t r = 0; r < sizeof(prefix_rows) / sizeof(prefix_rows[0]); r++) {
            CpuState s;
            setup_identity_compute(&s);
            int ok = 1;
            for (int k = 0; k < 3; k++) ok &= mtvc_in_lane(&s, aot, k, prefix_rows[r].wrote[k]);
            uint32_t readback[3] = {0};
            for (int k = 0; k < 3; k++)
                ok &= mfvc_in_lane(&s, aot, k, &readback[k]) && readback[k] == prefix_rows[r].reads[k];
            if (!ok)
                fprintf(stderr, "mtvc/mfvc prefixes %s row %zu: wrote %08x,%08x,%08x read %08x,%08x,%08x\n",
                        lane_names[aot], r, prefix_rows[r].wrote[0], prefix_rows[r].wrote[1],
                        prefix_rows[r].wrote[2], readback[0], readback[1], readback[2]);
            CHECKB(bad, ok, "mtvc to the S/T/D prefixes keeps the bits the PSP reads back");
        }
        for (size_t r = 0; r < sizeof(rcx_rows) / sizeof(rcx_rows[0]); r++) {
            CpuState s;
            setup_identity_compute(&s);
            sr_vfpu_thread_ctrl_init(&s);
            int ok = 1;
            for (int k = 0; k < 8; k++) ok &= mtvc_in_lane(&s, aot, 8 + k, rcx_rows[r].wrote[k]);
            uint32_t readback[8] = {0};
            for (int k = 0; k < 8; k++)
                ok &= mfvc_in_lane(&s, aot, 8 + k, &readback[k]) && readback[k] == rcx_rows[r].reads[k];
            if (!ok)
                fprintf(stderr, "mtvc/mfvc RCX %s row %zu: RCX0 wrote %08x read %08x\n", lane_names[aot],
                        r, rcx_rows[r].wrote[0], readback[0]);
            CHECKB(bad, ok, "mtvc to RCX0-7 keeps bits 0-19 and reads 0x3f8 above them");
            if (aot) {
                CHECKB(bad, vrndi >= 0, "vrndi.s word is in the overlap-diff header (AOT emits it)");
                if (vrndi >= 0) overlap_diff_run_codegen(&s, vrndi);
            } else {
                CHECKB(bad, sr_vfpu_interp(&s, 0xd0210000u) == SR_VFPU_COMPUTE,
                       "vrndi.s after an RCX write executes");
            }
            ok = s.vi[0] == rcx_rows[r].draw;
            for (int k = 0; k < 8; k++) {
                readback[k] = 0u;
                ok &= mfvc_in_lane(&s, aot, 8 + k, &readback[k]) && readback[k] == rcx_rows[r].after[k];
            }
            if (!ok)
                fprintf(stderr, "vrndi.s after mtvc RCX %s row %zu: drew %08x RCX0 %08x\n",
                        lane_names[aot], r, s.vi[0], readback[0]);
            CHECKB(bad, ok, "vrndi.s after an RCX write draws the PSP word and leaves its RCX0-7");
        }

        CpuState control;
        setup_identity_compute(&control);
        uint32_t readback = 0u;
        for (int k = 3; k < 8; k++) {
            const int wrote = mtvc_in_lane(&control, aot, k, 0x123456f9u);
            const int read = mfvc_in_lane(&control, aot, k, &readback);
            CHECKB(bad, wrote && read && readback == control_reads[k - 3],
                   "mtvc/mfvc preserves existing behavior of VFPU_CC and controls $132-$135");
        }
        const int wrote_zero = run_vfpu_control_transfer(&control, aot, "mtvc-zero-rcx0",
                                                          cop2_transfer(7, 0, 136));
        const int read_rcx0 = mfvc_in_lane(&control, aot, 8, &readback);
        CHECKB(bad, wrote_zero && read_rcx0 && readback == 0x3f800000u,
               "mtvc from $zero installs RCX0's fixed upper bits");
        const int read_zero = run_vfpu_control_transfer(&control, aot, "mfvc-zero-rcx0",
                                                         cop2_transfer(3, 0, 136));
        CHECKB(bad, read_zero && control.r[0] == 0u, "mfvc into $zero ignores the destination write");
    }
    return bad;
}

/* Run one PSP-VFPU-FORMS-001 word in both lanes from the probe's image (word i =
 * 0x3f800000 | i << 16, VFPU_CC 0x15, identity prefixes) with the source lanes at image
 * 0 and 1 (C000 / S000) and, when rcx is given, RCX0-7 written. Both lanes must end with
 * exactly want_n destination words at image dest.. (the measured ones) and every other
 * register and control word unchanged, except RCX0-7 = rcx_after for a draw. */
static int forms_cell(const char *form, uint32_t a, uint32_t b, const uint32_t *rcx,
                      const uint32_t *want, int want_n, int dest, const uint32_t *rcx_after) {
    const int c = find_overlap_diff_case(form);
    CpuState before, expect, aot, interp;
    setup_identity_compute(&before);
    for (int i = 0; i < 128; i++) before.vi[i] = 0x3f800000u | ((uint32_t)i << 16);
    before.vi[0] = a;
    before.vi[1] = b;
    before.vfpuCtrl[3] = 0x15u;
    if (rcx) memcpy(&before.vfpuCtrl[8], rcx, 8 * sizeof(uint32_t));
    else sr_vfpu_thread_ctrl_init(&before);
    expect = before;
    for (int i = 0; i < want_n; i++) expect.vi[dest + i] = want[i];
    if (rcx_after) memcpy(&expect.vfpuCtrl[8], rcx_after, 8 * sizeof(uint32_t));
    aot = interp = before;
    const int kind = c >= 0 ? sr_vfpu_interp(&interp, overlap_diff_cases[c].w) : -1;
    if (c >= 0) overlap_diff_run_codegen(&aot, c);
    const int ok = c >= 0 && kind == SR_VFPU_COMPUTE &&
                   memcmp(&interp, &expect, sizeof(expect)) == 0 &&
                   memcmp(&aot, &expect, sizeof(expect)) == 0;
    g_checks++;
    if (!ok) {
        g_failures++;
        fprintf(stderr, "FAIL: PSP-VFPU-FORMS-001 %s in=0x%08x,0x%08x kind=%d lane0 psp=0x%08x "
                "aot=0x%08x interp=0x%08x\n", form, a, b, kind, want[0], aot.vi[dest],
                interp.vi[dest]);
    }
    return !ok;
}

static int check_vfpu_forms_measured(void) {
    /* PSP-VFPU-FORMS-001 (PSP-3000, 6.61, 2026-10-28, probe case vfpu-forms, issue #326;
     * docs/HARDWARE_ORACLE.md): the no-prefix result words of the probe's own words,
     * copied from its stream (both passes were identical). Before this change the AOT
     * raised Unsupported for every one of these forms and the interpreter answered
     * SR_VFPU_OTHER, so each cell failed. Each runs the AOT body tools/codegen.py emits
     * (via the overlap-diff header) and the production interpreter. */
    /* vh2f.s C200, S000: the source word (low half first) and C200 lanes 0-1. */
    static const uint32_t h2f_s[12][3] = {
        {0x80000000u, 0x00000000u, 0x80000000u}, {0x80010001u, 0x00000000u, 0x80000000u},
        {0x020003ffu, 0x00000000u, 0x00000000u}, {0x3c000400u, 0x38800000u, 0x3f800000u},
        {0xc0007bffu, 0x477fe000u, 0xc0000000u}, {0xfc007c00u, 0x7f800000u, 0xff800000u},
        {0x7e007c01u, 0x7f800001u, 0x7f800200u}, {0xfe007fffu, 0x7f8003ffu, 0xff800200u},
        {0xb7ff3555u, 0x3eaaa000u, 0xbeffe000u}, {0x12345640u, 0x42c80000u, 0x3a468000u},
        {0xfbff8400u, 0xb8800000u, 0xc77fe000u}, {0xfdff83ffu, 0x80000000u, 0xff8001ffu},
    };
    /* vh2f.p C200, C000 (and in place, C000, C000): two source words, four lanes. */
    static const uint32_t h2f_p[6][6] = {
        {0x80000000u, 0x80010001u, 0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u},
        {0x020003ffu, 0x3c000400u, 0x00000000u, 0x00000000u, 0x38800000u, 0x3f800000u},
        {0xc0007bffu, 0xfc007c00u, 0x477fe000u, 0xc0000000u, 0x7f800000u, 0xff800000u},
        {0x7e007c01u, 0xfe007fffu, 0x7f800001u, 0x7f800200u, 0x7f8003ffu, 0xff800200u},
        {0xb7ff3555u, 0x12345640u, 0x3eaaa000u, 0xbeffe000u, 0x42c80000u, 0x3a468000u},
        {0xfbff8400u, 0xfdff83ffu, 0xb8800000u, 0xc77fe000u, 0x80000000u, 0xff8001ffu},
    };
    /* vuc2i.s C200, S000: the source word and C200 lanes 0-3. */
    static const uint32_t uc2i[10][5] = {
        {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
        {0xffffffffu, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu},
        {0x7f80ff01u, 0x00808080u, 0x7fffffffu, 0x40404040u, 0x3fbfbfbfu},
        {0x80402010u, 0x08080808u, 0x10101010u, 0x20202020u, 0x40404040u},
        {0x01020304u, 0x02020202u, 0x01818181u, 0x01010101u, 0x00808080u},
        {0xfedcba98u, 0x4c4c4c4cu, 0x5d5d5d5du, 0x6e6e6e6eu, 0x7f7f7f7fu},
        {0x3f800000u, 0x00000000u, 0x00000000u, 0x40404040u, 0x1f9f9f9fu},
        {0x7fc00000u, 0x00000000u, 0x00000000u, 0x60606060u, 0x3fbfbfbfu},
        {0x00000001u, 0x00808080u, 0x00000000u, 0x00000000u, 0x00000000u},
        {0x00ff00ffu, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    };
    /* vsocp.s C200, S000: the operand and C200 lanes 0-1. */
    static const uint32_t socp_s[22][3] = {
        {0x00000000u, 0x3f800000u, 0x00000000u}, {0x80000000u, 0x3f800000u, 0x00000000u},
        {0x3e800000u, 0x3f400000u, 0x3e800000u}, {0x3f000000u, 0x3f000000u, 0x3f000000u},
        {0x3f800000u, 0x00000000u, 0x3f800000u}, {0x3fc00000u, 0x00000000u, 0x3f800000u},
        {0x40000000u, 0x00000000u, 0x3f800000u}, {0xbf000000u, 0x3f800000u, 0x00000000u},
        {0xbf800000u, 0x3f800000u, 0x00000000u}, {0xc0000000u, 0x3f800000u, 0x00000000u},
        {0x7f800000u, 0x00000000u, 0x3f800000u}, {0xff800000u, 0x3f800000u, 0x00000000u},
        {0x7fc00000u, 0x7f800001u, 0x7f800001u}, {0xffc00000u, 0x7f800001u, 0x7f800001u},
        {0x7f800001u, 0x7f800001u, 0x7f800001u}, {0x00000001u, 0x3f800000u, 0x00000000u},
        {0x80000001u, 0x3f800000u, 0x00000000u}, {0x3f7fffffu, 0x33800000u, 0x3f7fffffu},
        {0x3f800001u, 0x00000000u, 0x3f800000u}, {0x33800000u, 0x3f7fffffu, 0x33800000u},
        {0xb3800000u, 0x3f800000u, 0x00000000u}, {0x3f400000u, 0x3e800000u, 0x3f400000u},
    };
    /* vsocp.p C200, C000: two operands and C200 lanes 0-3. */
    static const uint32_t socp_p[11][6] = {
        {0x00000000u, 0x80000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
        {0x3e800000u, 0x3f000000u, 0x3f400000u, 0x3e800000u, 0x3f000000u, 0x3f000000u},
        {0x3f800000u, 0x3fc00000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u},
        {0x40000000u, 0xbf000000u, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
        {0xbf800000u, 0xc0000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
        {0x7f800000u, 0xff800000u, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
        {0x7fc00000u, 0xffc00000u, 0x7f800001u, 0x7f800001u, 0x7f800001u, 0x7f800001u},
        {0x7f800001u, 0x00000001u, 0x7f800001u, 0x7f800001u, 0x3f800000u, 0x00000000u},
        {0x80000001u, 0x3f7fffffu, 0x3f800000u, 0x00000000u, 0x33800000u, 0x3f7fffffu},
        {0x3f800001u, 0x33800000u, 0x00000000u, 0x3f800000u, 0x3f7fffffu, 0x33800000u},
        {0xb3800000u, 0x3f400000u, 0x3f800000u, 0x00000000u, 0x3e800000u, 0x3f400000u},
    };
    /* vwbn.s S200, S000, e: the 28 operands, then the result word at each exponent. */
    static const uint32_t wbn_in[28] = {
        0x00000000u, 0x80000000u, 0x3f800000u, 0x3fc00000u, 0x40000000u, 0x40400000u,
        0x40b00000u, 0x3f000000u, 0x3f400000u, 0x3e800000u, 0x2edbe6ffu, 0x501502f9u,
        0x4b000000u, 0x4b800001u, 0x4e800000u, 0xc0500000u, 0xbe99999au, 0x7f7fffffu,
        0x00800000u, 0x00400000u, 0x00000001u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
        0x7f800001u, 0x40490fdbu, 0x12345678u, 0x8abcdef0u,
    };
    static const uint32_t wbn_e[8] = {0x00u, 0x01u, 0x7eu, 0x7fu, 0x80u, 0x96u, 0xfeu, 0xffu};
    static const uint32_t wbn_out[8][28] = {
        {
            0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00400000u,
            0x00600000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x005fe000u, 0x001502f9u,
            0x00000000u, 0x00000080u, 0x00000000u, 0x80500000u, 0x80334000u, 0x007fc000u,
            0x00000000u, 0x00400000u, 0x00000001u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
            0x7f800001u, 0x00490fdbu, 0x00456780u, 0x801bde00u,
        },
        {
            0x00800000u, 0x80800000u, 0x00800000u, 0x00800000u, 0x00800000u, 0x00800000u,
            0x00b00000u, 0x00800000u, 0x00800000u, 0x00800000u, 0x00eff000u, 0x00fc8000u,
            0x00800000u, 0x00800040u, 0x00800000u, 0x80800000u, 0x8099a000u, 0x00ffe000u,
            0x00800000u, 0x00c00000u, 0x00800001u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
            0x7f800001u, 0x00ed8000u, 0x00a2b3c0u, 0x80cdef00u,
        },
        {
            0x3f000000u, 0xbf000000u, 0x3f000000u, 0x3f000000u, 0x3f000000u, 0x3f000000u,
            0x3f000000u, 0x3f000000u, 0x3f400000u, 0x3f400000u, 0x3f6df37fu, 0x3f540be4u,
            0x3f000000u, 0x3f000200u, 0x3f000000u, 0xbf400000u, 0xbf4ccccdu, 0x3f7fffffu,
            0x3f000400u, 0x3f400000u, 0x3f000001u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
            0x7f800001u, 0x3f243f6cu, 0x3f002d15u, 0xbf005e6fu,
        },
        {
            0x3f800000u, 0xbf800000u, 0x3f800000u, 0x3fc00000u, 0x3f800000u, 0x3f800000u,
            0x3fc00000u, 0x3fc00000u, 0x3fe00000u, 0x3fa00000u, 0x3fb6f9bfu, 0x3faa05f2u,
            0x3f800000u, 0x3f800100u, 0x3f800000u, 0xbfa00000u, 0xbfa66666u, 0x3fff8000u,
            0x3f800200u, 0x3fc00000u, 0x3f800001u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
            0x7f800001u, 0x3f921fb6u, 0x3f80168au, 0xbf802f37u,
        },
        {
            0x40000000u, 0xc0000000u, 0x40400000u, 0x40600000u, 0x40000000u, 0x40400000u,
            0x40600000u, 0x40200000u, 0x40300000u, 0x40100000u, 0x401b7cdfu, 0x401502f9u,
            0x40000000u, 0x40000080u, 0x40000000u, 0xc0500000u, 0xc0133333u, 0x407fc000u,
            0x40000100u, 0x40400000u, 0x40000001u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
            0x7f800001u, 0x40490fdbu, 0x40000b45u, 0xc000179bu,
        },
        {
            0x4b000000u, 0xcb000000u, 0x4b010000u, 0x4b018000u, 0x4b020000u, 0x4b030000u,
            0x4b058000u, 0x4b008000u, 0x4b00c000u, 0x4b004000u, 0x4b006df3u, 0x4b0be400u,
            0x4b000000u, 0x4b000002u, 0x4b000000u, 0xcb034000u, 0xcb004cccu, 0x4b7fff00u,
            0x4b040000u, 0x4b400000u, 0x4b000001u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
            0x7f800001u, 0x4b03243fu, 0x4b2d159eu, 0xcb5e6f78u,
        },
        {
            0x7f000000u, 0xff000000u, 0x7f000100u, 0x7f000180u, 0x7f000200u, 0x7f000300u,
            0x7f000580u, 0x7f000000u, 0x7f400000u, 0x7f400000u, 0x7f6df37fu, 0x7f000254u,
            0x7f008000u, 0x7f010000u, 0x7f400000u, 0xff000340u, 0xff4ccccdu, 0x7f7fffffu,
            0x7f000400u, 0x7f400000u, 0x7f000001u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
            0x7f800001u, 0x7f000324u, 0x7f002d15u, 0xff005e6fu,
        },
        {
            0x7f800000u, 0xff800000u, 0x7f800000u, 0x7fc00000u, 0x7f800100u, 0x7f800180u,
            0x7f8002c0u, 0x7fc00000u, 0x7fe00000u, 0x7fa00000u, 0x7fb6f9bfu, 0x7f80012au,
            0x7f804000u, 0x7f808000u, 0x7fa00000u, 0xff8001a0u, 0xffa66666u, 0x7fffffffu,
            0x7f800200u, 0x7fc00000u, 0x7f800001u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
            0x7f800001u, 0x7f800192u, 0x7f80168au, 0xff802f37u,
        },
    };
    /* vrndf1.s / vrndf2.s S000 from 17 written RCX states: RCX0-7 written, the vrndf1
     * and vrndf2 words, and RCX0-7 after the draw (the same for both forms). */
    static const uint32_t rndf[17][18] = {
        {0x3f80ace0u, 0x3f809bdfu, 0x3f800000u, 0x3f800000u, 0x3f802468u, 0x3f801357u, 0x3f800000u, 0x3f800000u,
         0x3fa7424au, 0x4027424au, 0x3f80cf61u, 0x3f8072e9u, 0x3f800000u, 0x3f800000u, 0x3f802579u, 0x3f80e5adu, 0x3f800000u, 0x3f800000u},
        {0x3f81bdf1u, 0x3f809bdfu, 0x3f800001u, 0x3f800000u, 0x3f803579u, 0x3f801347u, 0x3f800000u, 0x3f808000u,
         0x3fd0cae1u, 0x4050cae1u, 0x3f8056feu, 0x3f8073e1u, 0x3f800000u, 0x3f800002u, 0x3f80bf13u, 0x3f80e7bdu, 0x3f808000u, 0x3f800000u},
        {0x3f82cf02u, 0x3f809bdfu, 0x3f80ffffu, 0x3f80e6d8u, 0x3f80468au, 0x3f801377u, 0x3f807fffu, 0x3f80c4d5u,
         0x3fe61d45u, 0x40661d45u, 0x3f80de9bu, 0x3f8070f9u, 0x3f80e6d8u, 0x3f80cdb1u, 0x3f8058acu, 0x3f80e18du, 0x3f80c4d5u, 0x3f8009abu},
        {0x3f83e013u, 0x3f809bdfu, 0x3f800000u, 0x3f800001u, 0x3f80579bu, 0x3f801367u, 0x3f808000u, 0x3f800000u,
         0x3fe3d82eu, 0x4063d82eu, 0x3f806638u, 0x3f8071f1u, 0x3f800001u, 0x3f800005u, 0x3f80f246u, 0x3f80e39du, 0x3f800000u, 0x3f808000u},
        {0x3f8ff124u, 0x3f809bdfu, 0x3f80fffeu, 0x3f800000u, 0x3f8068acu, 0x3f801317u, 0x3f80ffffu, 0x3f80c000u,
         0x3fcd64abu, 0x404d64abu, 0x3f81edd5u, 0x3f8076c9u, 0x3f800000u, 0x3f80000du, 0x3f808bdfu, 0x3f80ededu, 0x3f80c000u, 0x3f808000u},
        {0x3f800235u, 0x3f819bdfu, 0x3f80ffffu, 0x3f80cdefu, 0x3f8079beu, 0x3f801307u, 0x3f80ffffu, 0x3f8089abu,
         0x3fce8920u, 0x404e8920u, 0x3f817572u, 0x3f8077c1u, 0x3f80cdefu, 0x3f809bedu, 0x3f802579u, 0x3f80effdu, 0x3f8089abu, 0x3f801357u},
        {0x3f8f1346u, 0x3f8f9bdfu, 0x3f8f6e50u, 0x3f8fffffu, 0x3f808acfu, 0x3f801337u, 0x3f80907fu, 0x3f807fffu,
         0x3fe0e035u, 0x4060e035u, 0x3f80fd0fu, 0x3f8074d9u, 0x3f80ffffu, 0x3f806e4du, 0x3f80bf12u, 0x3f80e9cdu, 0x3f807fffu, 0x3f809080u},
        {0x3f882457u, 0x3f879bdfu, 0x3f865a5au, 0x3f85ffffu, 0x3f849be0u, 0x3f831327u, 0x3f825a5au, 0x3f81ffffu,
         0x3f98ab4du, 0x4018ab4du, 0x3f8084acu, 0x3f8075d1u, 0x3f80ffffu, 0x3f80b0d0u, 0x3f8058acu, 0x3f80ebddu, 0x3f80ffffu, 0x3f806c8eu},
        {0x3f803568u, 0x3f809bdfu, 0x3f800000u, 0x3f800000u, 0x3f80acf1u, 0x3f8013d7u, 0x3f800000u, 0x3f800000u,
         0x3ff386f2u, 0x407386f2u, 0x3f800c49u, 0x3f807aa9u, 0x3f800000u, 0x3f800000u, 0x3f80f246u, 0x3f80f52du, 0x3f800000u, 0x3f800000u},
        {0x3f814679u, 0x3f809bdfu, 0x3f800001u, 0x3f800000u, 0x3f80be02u, 0x3f8013c7u, 0x3f800000u, 0x3f808000u,
         0x3f9d0f89u, 0x401d0f89u, 0x3f8093e6u, 0x3f807ba1u, 0x3f800000u, 0x3f800002u, 0x3f808bdfu, 0x3f80f73du, 0x3f808000u, 0x3f800000u},
        {0x3f82578au, 0x3f809bdfu, 0x3f80ffffu, 0x3f80e6d8u, 0x3f80cf13u, 0x3f8013f7u, 0x3f807fffu, 0x3f80c4d5u,
         0x3fb261edu, 0x403261edu, 0x3f801b83u, 0x3f8078b9u, 0x3f80e6d8u, 0x3f80cdb1u, 0x3f802579u, 0x3f80f10du, 0x3f80c4d5u, 0x3f8009abu},
        {0x3f83689bu, 0x3f809bdfu, 0x3f800000u, 0x3f800001u, 0x3f80e024u, 0x3f8013e7u, 0x3f808000u, 0x3f800000u,
         0x3fb01cd6u, 0x40301cd6u, 0x3f80a320u, 0x3f8079b1u, 0x3f800001u, 0x3f800005u, 0x3f80bf12u, 0x3f80f31du, 0x3f800000u, 0x3f808000u},
        {0x3f8f79acu, 0x3f809bdfu, 0x3f80fffeu, 0x3f800000u, 0x3f80f135u, 0x3f801397u, 0x3f80ffffu, 0x3f80c000u,
         0x3f99a953u, 0x4019a953u, 0x3f812abdu, 0x3f807e89u, 0x3f800000u, 0x3f80000du, 0x3f8058acu, 0x3f80fd6du, 0x3f80c000u, 0x3f808000u},
        {0x3f808abdu, 0x3f819bdfu, 0x3f80ffffu, 0x3f80cdefu, 0x3f800246u, 0x3f801387u, 0x3f80ffffu, 0x3f8089abu,
         0x3f9acdc8u, 0x401acdc8u, 0x3f81b25au, 0x3f807f81u, 0x3f80cdefu, 0x3f809bedu, 0x3f80f245u, 0x3f80ff7du, 0x3f8089abu, 0x3f801357u},
        {0x3f8f9bceu, 0x3f8f9bdfu, 0x3f8f6e50u, 0x3f8fffffu, 0x3f801357u, 0x3f8013b7u, 0x3f80907fu, 0x3f807fffu,
         0x3fad24ddu, 0x402d24ddu, 0x3f8039f7u, 0x3f807c99u, 0x3f80ffffu, 0x3f806e4du, 0x3f808bdfu, 0x3f80f94du, 0x3f807fffu, 0x3f809080u},
        {0x3f88acdfu, 0x3f879bdfu, 0x3f865a5au, 0x3f85ffffu, 0x3f842468u, 0x3f8313a7u, 0x3f825a5au, 0x3f81ffffu,
         0x3fe4eff5u, 0x4064eff5u, 0x3f80c194u, 0x3f807d91u, 0x3f80ffffu, 0x3f80b0d0u, 0x3f802578u, 0x3f80fb5du, 0x3f80ffffu, 0x3f806c8eu},
        {0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u,
         0x3f894e24u, 0x40094e24u, 0x3f800dceu, 0x3f804042u, 0x3f800008u, 0x3f800014u, 0x3f800001u, 0x3f800008u, 0x3f800000u, 0x3f800000u},
    };
    static const char *const wbn_forms[8] = {"wbn-s-00", "wbn-s-01", "wbn-s-7e", "wbn-s-7f",
                                             "wbn-s-80", "wbn-s-96", "wbn-s-fe", "wbn-s-ff"};
    int bad = 0;
    for (int i = 0; i < 12; i++)
        bad |= forms_cell("h2f-s-forms", h2f_s[i][0], 0x7a5a5a5au, NULL, &h2f_s[i][1], 2, 32, NULL);
    for (int i = 0; i < 6; i++) {
        bad |= forms_cell("h2f-p-forms", h2f_p[i][0], h2f_p[i][1], NULL, &h2f_p[i][2], 4, 32, NULL);
        bad |= forms_cell("h2f-p-inplace", h2f_p[i][0], h2f_p[i][1], NULL, &h2f_p[i][2], 4, 0, NULL);
    }
    for (int i = 0; i < 10; i++)
        bad |= forms_cell("uc2i-s-forms", uc2i[i][0], 0x7a5a5a5au, NULL, &uc2i[i][1], 4, 32, NULL);
    for (int i = 0; i < 22; i++)
        bad |= forms_cell("socp-s-forms", socp_s[i][0], 0x7a5a5a5au, NULL, &socp_s[i][1], 2, 32, NULL);
    for (int i = 0; i < 11; i++)
        bad |= forms_cell("socp-p-forms", socp_p[i][0], socp_p[i][1], NULL, &socp_p[i][2], 4, 32, NULL);
    for (int e = 0; e < 8; e++) {
        const int c = find_overlap_diff_case(wbn_forms[e]);
        CHECKB(bad, c >= 0 && ((overlap_diff_cases[c].w >> 16) & 0xffu) == wbn_e[e],
               "vwbn.s probe word carries its exponent");
        for (int i = 0; i < 28; i++)
            bad |= forms_cell(wbn_forms[e], wbn_in[i], 0x7a5a5a5au, NULL, &wbn_out[e][i], 1, 32, NULL);
    }
    for (int k = 0; k < 17; k++) {
        bad |= forms_cell("rndf1-s-forms", 0x7a5a5a5au, 0x7a5a5a5au, rndf[k], &rndf[k][8], 1, 0,
                          &rndf[k][10]);
        bad |= forms_cell("rndf2-s-forms", 0x7a5a5a5au, 0x7a5a5a5au, rndf[k], &rndf[k][9], 1, 0,
                          &rndf[k][10]);
    }
    /* Outside the measured domain the interpreter refuses with no state change (the AOT
     * body stops the run on the same prefix test; tools/test_codegen_vfpu_fallback.py
     * executes that branch): a prefix no record covers, and the widths no cell covered. The
     * prefixes that are recorded are in check_pspautotests_prefixes() and prefixed[] below. */
    static const struct { uint32_t w, pfx[3]; } refused[] = {
        {0xd0338008u, {0xe4u, 0xe4u, 0u}},      /* vh2f.t */
        {0xd0338088u, {0xe4u, 0xe4u, 0u}},      /* vh2f.q */
        {0xd0380008u, {0x5001bu, 0xe4u, 0u}},   /* vuc2i.s, swizzle off lane 0 */
        {0xd0380088u, {0xe4u, 0xe4u, 0u}},      /* vuc2i.p */
        {0xd0458008u, {0xe4u, 0xe4u, 0u}},      /* vsocp.t */
        {0xd37f0088u, {0xe4u, 0xe4u, 0u}},      /* vwbn.p */
        {0xd3e08080u, {0xe4u, 0xe4u, 0u}},      /* vwbn.q */
    };
    for (size_t r = 0; r < sizeof(refused) / sizeof(refused[0]); r++) {
        CpuState s;
        setup_identity_compute(&s);
        sr_vfpu_thread_ctrl_init(&s);
        for (int i = 0; i < 128; i++) s.vi[i] = 0x3f800000u | ((uint32_t)i << 16);
        for (int i = 0; i < 3; i++) s.vfpuCtrl[i] = refused[r].pfx[i];
        const CpuState before = s;
        const int kind = sr_vfpu_interp(&s, refused[r].w);
        CHECKB(bad, kind == SR_VFPU_OTHER && memcmp(&s, &before, sizeof(s)) == 0,
               "unmeasured vfpu-forms width or prefix fails closed with no state change");
    }
    /* The prefix cells of PSP-VFPU-FORMS-001 (docs/HARDWARE_ORACLE.md): negate-all flips the raw
     * sign bit of each source word of vh2f, vuc2i and vwbn; vh2f under w,z,y,x with lanes 0 and 2
     * negated reads +0, then negated, for a lane outside the width; vsocp ignores both. */
    static const struct { const char *form; uint32_t sp, src[2], want[4]; int n; } prefixed[] = {
        {"h2f-p-forms", 0xf00e4u, {0x3c00c000u, 0x7c010000u}, {0xc0000000u, 0xbf800000u, 0x00000000u, 0xff800001u}, 4},
        {"h2f-p-forms", 0x5001bu, {0x3c00c000u, 0x7c010000u}, {0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u}, 4},
        {"uc2i-s-forms", 0xf00e4u, {0x80402010u, 0u}, {0x08080808u, 0x10101010u, 0x20202020u, 0x00000000u}, 4},
        {"wbn-s-7f", 0xf00e4u, {0x40b00000u, 0u}, {0xbfc00000u, 0u, 0u, 0u}, 1},
        {"socp-p-forms", 0xf00e4u, {0x3e800000u, 0xbf000000u}, {0x3f400000u, 0x3e800000u, 0x3f800000u, 0x00000000u}, 4},
        {"socp-p-forms", 0x5001bu, {0x3e800000u, 0xbf000000u}, {0x3f400000u, 0x3e800000u, 0x3f800000u, 0x00000000u}, 4},
    };
    for (size_t r = 0; r < sizeof(prefixed) / sizeof(prefixed[0]); r++) {
        const int c = find_overlap_diff_case(prefixed[r].form);
        CpuState before, expect, aot, interp;
        setup_identity_compute(&before);
        for (int i = 0; i < 128; i++) before.vi[i] = 0x3f800000u | ((uint32_t)i << 16);
        before.vi[0] = prefixed[r].src[0];
        before.vi[1] = prefixed[r].src[1];
        expect = before;
        for (int i = 0; i < prefixed[r].n; i++) expect.vi[32 + i] = prefixed[r].want[i];
        before.vfpuCtrl[0] = prefixed[r].sp;
        aot = interp = before;
        const int kind = c >= 0 ? sr_vfpu_interp(&interp, overlap_diff_cases[c].w) : -1;
        if (c >= 0) overlap_diff_run_codegen(&aot, c);
        CHECKB(bad, kind == SR_VFPU_COMPUTE && memcmp(&interp, &expect, sizeof(expect)) == 0 &&
                        memcmp(&aot, &expect, sizeof(expect)) == 0,
               "a vfpu-forms word under a recorded S prefix writes the recorded rule's words");
    }
    return bad;
}

/* Forms a PSP executes that both lanes refused until now (issue #326 boundary): vdet, vsbn.s,
 * vt5551.q/vt5650.q and the vc2i/vuc2i words with .q size bits. The expected words are result
 * words of the pspautotests e37443a6 tests/cpu/vfpu .expected files (recorded on a PSP). A form the
 * generated code emits directly runs through its body (the overlap-diff header) and the
 * interpreter; a form it routes to sr_vfpu_interp runs through the interpreter alone. */
static int psp_autotest_cell(const char *label, const char *form, uint32_t routed_word,
                             const CpuState *before, const CpuState *expect) {
    const int c = form != NULL ? find_overlap_diff_case(form) : -1;
    const uint32_t w = form == NULL ? routed_word : c >= 0 ? overlap_diff_cases[c].w : 0u;
    CpuState interp = *before, aot = *before;
    const int kind = (form == NULL || c >= 0) ? sr_vfpu_interp(&interp, w) : -1;
    int ok = kind == SR_VFPU_COMPUTE && memcmp(&interp, expect, sizeof(*expect)) == 0;
    if (form != NULL) {
        if (c >= 0) overlap_diff_run_codegen(&aot, c);
        ok &= c >= 0 && memcmp(&aot, expect, sizeof(*expect)) == 0;
    }
    g_checks++;
    if (ok) return 0;
    g_failures++;
    fprintf(stderr, "FAIL: pspautotests %s word 0x%08x kind=%d\n", label, w, kind);
    return 1;
}

/* Words outside the recorded domain refuse with no state change, prefixes not consumed. */
static int psp_autotest_refused(const char *label, uint32_t w, uint32_t sp, uint32_t tp, uint32_t dp) {
    CpuState s;
    setup_identity_compute(&s);
    for (int i = 0; i < 128; i++) s.vi[i] = 0x3f800000u | ((uint32_t)i << 16);
    s.vfpuCtrl[0] = sp;
    s.vfpuCtrl[1] = tp;
    s.vfpuCtrl[2] = dp;
    const CpuState before = s;
    const int kind = sr_vfpu_interp(&s, w);
    g_checks++;
    if (kind == SR_VFPU_OTHER && memcmp(&s, &before, sizeof(s)) == 0) return 0;
    g_failures++;
    fprintf(stderr, "FAIL: pspautotests %s word 0x%08x was not refused (kind=%d)\n", label, w, kind);
    return 1;
}

static uint32_t psp_autotest_float_bits(float f) {
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}

/* vdet: s.x * t.y - s.y * t.x through the measured sum-of-products adder (sr_vfpu_dot_bits),
 * so vector.expected's s = (1, 2), t = (-0.1, 1000) gives 1000.199951 (0x447a0ccc), not the
 * 0x447a0ccd of a rounded product and a rounded subtract. */
static int check_pspautotests_vdet(void) {
    /* vector.expected vdet_p, vdet.p S000, C100, C200 over the first five test vectors: s.x,
     * s.y, t.x, t.y and the S000 word whose %f print the file records. */
    static const uint32_t vector_rows[25][5] = {
        {0x3f800000u, 0x40000000u, 0x3f800000u, 0x40000000u, 0x00000000u},
        {0x3f800000u, 0x40000000u, 0x40a00000u, 0x40c00000u, 0xc0800000u},
        {0x3f800000u, 0x40000000u, 0xbf800000u, 0xc0000000u, 0x00000000u},
        {0x3f800000u, 0x40000000u, 0xc0800000u, 0xc0a00000u, 0x40400000u},
        {0x3f800000u, 0x40000000u, 0xbdcccccdu, 0x447a0000u, 0x447a0cccu},
        {0x40a00000u, 0x40c00000u, 0x3f800000u, 0x40000000u, 0x40800000u},
        {0x40a00000u, 0x40c00000u, 0x40a00000u, 0x40c00000u, 0x00000000u},
        {0x40a00000u, 0x40c00000u, 0xbf800000u, 0xc0000000u, 0xc0800000u},
        {0x40a00000u, 0x40c00000u, 0xc0800000u, 0xc0a00000u, 0xbf800000u},
        {0x40a00000u, 0x40c00000u, 0xbdcccccdu, 0x447a0000u, 0x459c44ccu},
        {0xbf800000u, 0xc0000000u, 0x3f800000u, 0x40000000u, 0x00000000u},
        {0xbf800000u, 0xc0000000u, 0x40a00000u, 0x40c00000u, 0x40800000u},
        {0xbf800000u, 0xc0000000u, 0xbf800000u, 0xc0000000u, 0x00000000u},
        {0xbf800000u, 0xc0000000u, 0xc0800000u, 0xc0a00000u, 0xc0400000u},
        {0xbf800000u, 0xc0000000u, 0xbdcccccdu, 0x447a0000u, 0xc47a0cccu},
        {0xc0800000u, 0xc0a00000u, 0x3f800000u, 0x40000000u, 0xc0400000u},
        {0xc0800000u, 0xc0a00000u, 0x40a00000u, 0x40c00000u, 0x3f800000u},
        {0xc0800000u, 0xc0a00000u, 0xbf800000u, 0xc0000000u, 0x40400000u},
        {0xc0800000u, 0xc0a00000u, 0xc0800000u, 0xc0a00000u, 0x00000000u},
        {0xc0800000u, 0xc0a00000u, 0xbdcccccdu, 0x447a0000u, 0xc57a0800u},
        {0xbdcccccdu, 0x447a0000u, 0x3f800000u, 0x40000000u, 0xc47a0cccu},
        {0xbdcccccdu, 0x447a0000u, 0x40a00000u, 0x40c00000u, 0xc59c44ccu},
        {0xbdcccccdu, 0x447a0000u, 0xbf800000u, 0xc0000000u, 0x447a0cccu},
        {0xbdcccccdu, 0x447a0000u, 0xc0800000u, 0xc0a00000u, 0x457a0800u},
        {0xbdcccccdu, 0x447a0000u, 0xbdcccccdu, 0x447a0000u, 0x00000000u},
    };
    /* nan_gen.expected (inf * 0, inf - inf), signed_zero.expected (every vdet.p row, ending
     * with "1 - 1") and prefix_lanes.expected (vdet.p, no prefix), same layout. */
    static const uint32_t special_rows[11][5] = {
        {0x7f800000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x7f800001u},
        {0x7f800000u, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0x7f800001u},
        {0x3f800000u, 0x3f800000u, 0x80000000u, 0x80000000u, 0x00000000u},
        {0xbf800000u, 0xbf800000u, 0x00000000u, 0x00000000u, 0x00000000u},
        {0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u, 0x00000000u},
        {0x3f800000u, 0x3f800000u, 0x00000000u, 0x80000000u, 0x00000000u},
        {0x3f800000u, 0x3f800000u, 0x80000000u, 0x00000000u, 0x00000000u},
        {0x3f800000u, 0x3f800000u, 0x80000000u, 0x80000000u, 0x00000000u},
        {0x3f800000u, 0x3f800000u, 0x80000000u, 0x80000000u, 0x00000000u},
        {0x3f800000u, 0x3f800000u, 0x3f800000u, 0xbf800000u, 0xc0000000u},
        {0x3f800000u, 0x40000000u, 0x3f800000u, 0x3f800000u, 0xbf800000u},
    };
    int bad = 0;
    uint8_t si[4], ti[4], di[1];
    CpuState before, expect;
    vreg_idx(0x04, 2, si);
    vreg_idx(0x08, 2, ti);
    vreg_idx(0x00, 1, di);
    for (int k = 0; k < 36; k++) {
        const uint32_t *row = k < 25 ? vector_rows[k] : special_rows[k - 25];
        setup_identity_compute(&before);
        for (int i = 0; i < 128; i++) before.vi[i] = 0x3f800000u | ((uint32_t)i << 16);
        before.vi[si[0]] = row[0];
        before.vi[si[1]] = row[1];
        before.vi[ti[0]] = row[2];
        before.vi[ti[1]] = row[3];
        expect = before;
        expect.vi[di[0]] = row[4];
        bad |= psp_autotest_cell(k < 25 ? "vdet.p vector.expected" : "vdet.p special operands",
                                 "vdet-p-recorded", 0u, &before, &expect);
    }
    /* overlap.expected: vdet.p S000, C000, C100 with M000 = 1..16 and M100 = 101..116 in
     * column order writes 0xc2c80000 (-100) to S000 and leaves the rest of M000 alone. */
    setup_identity_compute(&before);
    for (int col = 0; col < 4; col++) {
        uint8_t m0[4], m1[4];
        vreg_idx(col, 4, m0);
        vreg_idx(0x04 | col, 4, m1);
        for (int r = 0; r < 4; r++) {
            before.vi[m0[r]] = psp_autotest_float_bits((float)(1 + 4 * col + r));
            before.vi[m1[r]] = psp_autotest_float_bits((float)(101 + 4 * col + r));
        }
    }
    expect = before;
    expect.vi[di[0]] = 0xc2c80000u;
    bad |= psp_autotest_cell("vdet.p overlap.expected", "vdet-p-overlap", 0u, &before, &expect);
    /* undefined.expected: every register S<m><c><r> holds 1000 + 100m + 10c + r and only S000
     * changes, to 0xc2c80000 (.p), 0x49a1aec0 (.t) and 0x4a21d454 (.q). The .t and .q words
     * are the adder over (s.x, s.y, s.z[, s.w]) and (t.y, -t.x, t.z[, t.w]). */
    static const struct { const char *form; uint32_t want; } undefined_rows[3] = {
        {"vdet-p-recorded", 0xc2c80000u}, {"vdet-t-recorded", 0x49a1aec0u},
        {"vdet-q-recorded", 0x4a21d454u},
    };
    setup_identity_compute(&before);
    for (int m = 0; m < 8; m++)
        for (int c = 0; c < 4; c++)
            for (int r = 0; r < 4; r++) {
                uint8_t one[1];
                vreg_idx((m << 2) | c | (r << 5), 1, one);
                before.vi[one[0]] = psp_autotest_float_bits((float)(1000 + 100 * m + 10 * c + r));
            }
    for (int k = 0; k < 3; k++) {
        expect = before;
        expect.vi[di[0]] = undefined_rows[k].want;
        bad |= psp_autotest_cell("vdet undefined.expected", undefined_rows[k].form, 0u, &before, &expect);
    }
    /* vdet.s (undefined.expected records +0 for one input, too little to fix a rule) stays refused. */
    bad |= psp_autotest_refused("vdet.s", 0x67080400u, 0xe4u, 0xe4u, 0u);
    /* PSP-VFPU-PREFIX-004 resolves the overlaps. Check the same S, T and D prefixes and plain forms. */
    static const struct { uint32_t w; int lane; float plain; } aliases[] = {
        {0xf2048080, 12, 4}, {0xf2088088, 44, 4},
        {0xf38000a0, 1, 2}, {0xf3808020, 2, 2}, {0xf38080a0, 3, 2},
    };
    for (unsigned i = 0; i < sizeof aliases / sizeof aliases[0]; i++) {
        CpuState s;
        setup_identity_compute(&s);
        for (int j = 0; j < 48; j++) s.v[j] = 2;
        const uint32_t w = aliases[i].w;
        const int lane = aliases[i].lane;
        const float x = aliases[i].plain;
        bad |= check_rest(s, w, lane, sr_vfpu_bits(x));
        s.vfpuCtrl[0] = 0xf00e4u;
        bad |= check_rest(s, w, lane, sr_vfpu_bits(-x));
        eat_prefix(&s);
        s.vfpuCtrl[1] = 0x1bu;
        bad |= check_rest(s, w, lane, sr_vfpu_bits(x));
        eat_prefix(&s);
        s.vfpuCtrl[2] = 1;
        bad |= check_rest(s, w, lane, sr_vfpu_bits(1));
    }
    /* The second encoding and the sizes no assembler writes remain unrecorded. */
    static const struct { const char *label; uint32_t w; } matrix[] = {
        {"vmscl.q, second encoding", 0xf3818088u}, {"vmscl.s", 0xf2040008u},
        {"vmmov.s", 0xf3800008u},
        {"vtfm2 of size .t", 0xf0848008u}, {"vtfm2 of size .q", 0xf0848088u}, {"vtfm3 of size .s", 0xf1040008u},
        {"vtfm3 of size .q", 0xf1048088u}, {"vtfm4 of size .s", 0xf1840008u}, {"vtfm4 of size .p", 0xf1840088u},
    };
    for (unsigned i = 0; i < sizeof(matrix) / sizeof(matrix[0]); i++) {
        bad |= psp_autotest_refused(matrix[i].label, matrix[i].w, 0xf00e4u, 0xe4u, 0u);
        bad |= psp_autotest_refused(matrix[i].label, matrix[i].w, 0xe4u, 0x1bu, 0u);
        bad |= psp_autotest_refused(matrix[i].label, matrix[i].w, 0xe4u, 0xe4u, 0x1u);
        CpuState plain;
        setup_identity_compute(&plain);
        g_checks++;
        if (sr_vfpu_interp(&plain, matrix[i].w) == SR_VFPU_OTHER) {
            g_failures++;
            bad = 1;
            fprintf(stderr, "FAIL: %s was refused without a prefix\n", matrix[i].label);
        }
    }
    return bad;
}

/* vsbn.s S010, S000, S100 (vector.expected checkVsbn): 19 source words, each against the eight
 * integer T words 0, 8, 16, 32, -127, -128, 128 and 129. A source whose exponent field is 0 or
 * 255 (the zeros and infinities here) is returned unchanged; otherwise its exponent field
 * becomes (127 + t) & 0xff. */
static int check_pspautotests_vsbn(void) {
    static const uint32_t t_words[8] = {0u, 8u, 16u, 32u, 0xffffff81u, 0xffffff80u, 128u, 129u};
    static const struct { uint32_t in, want[8]; } rows[19] = {
        {0x1e3ce508u, {0x3fbce508u, 0x43bce508u, 0x47bce508u, 0x4fbce508u, 0x003ce508u, 0x7fbce508u, 0x7fbce508u, 0x003ce508u}},
        {0x3f800000u, {0x3f800000u, 0x43800000u, 0x47800000u, 0x4f800000u, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x00000000u}},
        {0x42c80000u, {0x3fc80000u, 0x43c80000u, 0x47c80000u, 0x4fc80000u, 0x00480000u, 0x7fc80000u, 0x7fc80000u, 0x00480000u}},
        {0x4cbebc20u, {0x3fbebc20u, 0x43bebc20u, 0x47bebc20u, 0x4fbebc20u, 0x003ebc20u, 0x7fbebc20u, 0x7fbebc20u, 0x003ebc20u}},
        {0x40000000u, {0x3f800000u, 0x43800000u, 0x47800000u, 0x4f800000u, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x00000000u}},
        {0x40400000u, {0x3fc00000u, 0x43c00000u, 0x47c00000u, 0x4fc00000u, 0x00400000u, 0x7fc00000u, 0x7fc00000u, 0x00400000u}},
        {0x40800000u, {0x3f800000u, 0x43800000u, 0x47800000u, 0x4f800000u, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x00000000u}},
        {0x40a00000u, {0x3fa00000u, 0x43a00000u, 0x47a00000u, 0x4fa00000u, 0x00200000u, 0x7fa00000u, 0x7fa00000u, 0x00200000u}},
        {0x42c80000u, {0x3fc80000u, 0x43c80000u, 0x47c80000u, 0x4fc80000u, 0x00480000u, 0x7fc80000u, 0x7fc80000u, 0x00480000u}},
        {0x42cc0000u, {0x3fcc0000u, 0x43cc0000u, 0x47cc0000u, 0x4fcc0000u, 0x004c0000u, 0x7fcc0000u, 0x7fcc0000u, 0x004c0000u}},
        {0x42d00000u, {0x3fd00000u, 0x43d00000u, 0x47d00000u, 0x4fd00000u, 0x00500000u, 0x7fd00000u, 0x7fd00000u, 0x00500000u}},
        {0x42da0000u, {0x3fda0000u, 0x43da0000u, 0x47da0000u, 0x4fda0000u, 0x005a0000u, 0x7fda0000u, 0x7fda0000u, 0x005a0000u}},
        {0xc2c80000u, {0xbfc80000u, 0xc3c80000u, 0xc7c80000u, 0xcfc80000u, 0x80480000u, 0xffc80000u, 0xffc80000u, 0x80480000u}},
        {0xcb189680u, {0xbf989680u, 0xc3989680u, 0xc7989680u, 0xcf989680u, 0x80189680u, 0xff989680u, 0xff989680u, 0x80189680u}},
        {0xba83126fu, {0xbf83126fu, 0xc383126fu, 0xc783126fu, 0xcf83126fu, 0x8003126fu, 0xff83126fu, 0xff83126fu, 0x8003126fu}},
        {0xbf800000u, {0xbf800000u, 0xc3800000u, 0xc7800000u, 0xcf800000u, 0x80000000u, 0xff800000u, 0xff800000u, 0x80000000u}},
        {0x7f800000u, {0x7f800000u, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0x7f800000u}},
        {0xff800000u, {0xff800000u, 0xff800000u, 0xff800000u, 0xff800000u, 0xff800000u, 0xff800000u, 0xff800000u, 0xff800000u}},
        {0x80000000u, {0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u}},
    };
    int bad = 0;
    uint8_t si[1], ti[1], di[1];
    vreg_idx(0x00, 1, si);
    vreg_idx(0x04, 1, ti);
    vreg_idx(0x01, 1, di);
    for (int k = 0; k < 19; k++)
        for (int j = 0; j < 8; j++) {
            CpuState before, expect;
            setup_identity_compute(&before);
            for (int i = 0; i < 128; i++) before.vi[i] = 0x3f800000u | ((uint32_t)i << 16);
            before.vi[si[0]] = rows[k].in;
            before.vi[ti[0]] = t_words[j];
            expect = before;
            expect.vi[di[0]] = rows[k].want[j];
            bad |= psp_autotest_cell("vsbn.s vector.expected", "vsbn-s-recorded", 0u, &before, &expect);
        }
    /* No width but .s was recorded. */
    bad |= psp_autotest_refused("vsbn.p", 0x61040081u, 0xe4u, 0xe4u, 0u);
    bad |= psp_autotest_refused("vsbn.q", 0x61048081u, 0xe4u, 0xe4u, 0u);
    return bad;
}

/* vt5551.q and vt5650.q pack four colours into a pair, the even lane in the low half, like
 * vt4444.q. colors.expected (vt5551/vt5650.q C010.p, C000.q of FFFF00FF, 801100FF, 7F5500FF,
 * 00AA00FF) and overlap.expected (vt5551/vt5650.q C000, C000 with C000 = 1, 2, 3, 4). The
 * generated code routes both forms to sr_vfpu_interp. */
static int check_pspautotests_vt5551_vt5650(void) {
    static const uint32_t colors[4] = {0xffff00ffu, 0x801100ffu, 0x7f5500ffu, 0x00aa00ffu};
    static const uint32_t ones[4] = {0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u};
    static const struct { const char *label; uint32_t w; const uint32_t *src; uint32_t want[2]; } rows[4] = {
        {"vt5551.q colors.expected", 0xd05a8081u, colors, {0x881ffc1fu, 0x541f281fu}},
        {"vt5650.q colors.expected", 0xd05b8081u, colors, {0x101ff81fu, 0xa81f501fu}},
        {"vt5551.q overlap.expected", 0xd05a8080u, ones, {0x00004000u, 0x40002000u}},
        {"vt5650.q overlap.expected", 0xd05b8080u, ones, {0x00008000u, 0x80004000u}},
    };
    int bad = 0;
    for (int k = 0; k < 4; k++) {
        uint8_t si[4], di[2];
        CpuState before, expect;
        setup_identity_compute(&before);
        for (int i = 0; i < 128; i++) before.vi[i] = 0x3f800000u | ((uint32_t)i << 16);
        vreg_idx((int)((rows[k].w >> 8) & 0x7fu), 4, si);
        vreg_idx((int)(rows[k].w & 0x7fu), 2, di);
        for (int i = 0; i < 4; i++) before.vi[si[i]] = rows[k].src[i];
        expect = before;
        expect.vi[di[0]] = rows[k].want[0];
        expect.vi[di[1]] = rows[k].want[1];
        bad |= psp_autotest_cell(rows[k].label, NULL, rows[k].w, &before, &expect);
    }
    /* The other widths are unrecorded. */
    bad |= psp_autotest_refused("vt5551.p", 0xd05a0080u, 0xe4u, 0xe4u, 0u);
    bad |= psp_autotest_refused("vt5650.t", 0xd05b8000u, 0xe4u, 0xe4u, 0u);
    return bad;
}

/* convert.expected runs vc2i and vuc2i as the words 0xd0398081 and 0xd0388081, which carry the
 * .q size bits (C010, S000): the PSP widens the one source word S000 into C010 as the .s forms
 * do. The generated code routes vc2i to sr_vfpu_interp and emits vuc2i directly. */
static int check_pspautotests_byte_unpack_sizes(void) {
    static const uint32_t patterns[4] = {0x01234567u, 0xfedcba89u, 0xfccf00ffu, 0xffffffffu};
    static const uint32_t c2i[4][4] = {
        {0x67000000u, 0x45000000u, 0x23000000u, 0x01000000u},
        {0x89000000u, 0xba000000u, 0xdc000000u, 0xfe000000u},
        {0xff000000u, 0x00000000u, 0xcf000000u, 0xfc000000u},
        {0xff000000u, 0xff000000u, 0xff000000u, 0xff000000u},
    };
    static const uint32_t uc2i[4][4] = {
        {0x33b3b3b3u, 0x22a2a2a2u, 0x11919191u, 0x00808080u},
        {0x44c4c4c4u, 0x5d5d5d5du, 0x6e6e6e6eu, 0x7f7f7f7fu},
        {0x7fffffffu, 0x00000000u, 0x67e7e7e7u, 0x7e7e7e7eu},
        {0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu},
    };
    int bad = 0;
    uint8_t si[1], di[4];
    vreg_idx(0x00, 1, si);
    vreg_idx(0x01, 4, di);
    for (int p = 0; p < 4; p++)
        for (int f = 0; f < 2; f++) {
            CpuState before, expect;
            setup_identity_compute(&before);
            for (int i = 0; i < 128; i++) before.vi[i] = 0x3f800000u | ((uint32_t)i << 16);
            before.vi[si[0]] = patterns[p];
            expect = before;
            for (int i = 0; i < 4; i++) expect.vi[di[i]] = f == 0 ? c2i[p][i] : uc2i[p][i];
            bad |= psp_autotest_cell(f == 0 ? "vc2i .q size bits" : "vuc2i .q size bits",
                                     f == 0 ? NULL : "uc2i-q-recorded", 0xd0398081u, &before, &expect);
        }
    /* A .q source field with the transpose or row-offset bit names another word as a quad
     * than as a single; that, the .p and .t size bits and any prefix are unrecorded. */
    bad |= psp_autotest_refused("vc2i .q size, source field 0x20", 0xd039a081u, 0xe4u, 0xe4u, 0u);
    bad |= psp_autotest_refused("vuc2i .q size, source field 0x40", 0xd038c081u, 0xe4u, 0xe4u, 0u);
    bad |= psp_autotest_refused("vc2i .t size", 0xd0398001u, 0xe4u, 0xe4u, 0u);
    bad |= psp_autotest_refused("vuc2i .t size", 0xd0388001u, 0xe4u, 0xe4u, 0u);
    bad |= psp_autotest_refused("vc2i .q size under negate-all", 0xd0398081u, 0xf00e4u, 0xe4u, 0u);
    bad |= psp_autotest_refused("vuc2i .q size under a D prefix", 0xd0388081u, 0xe4u, 0xe4u, 0x1u);
    return bad;
}

/* Prefixes on every form pspautotests 49ed32cd tests/cpu/vfpu records with one (issue #5706):
 * prefix_consume, prefix_sat, prefix_ctrl, prefix_lanes and prefix_unpack .expected, with rows of
 * vrot, overlap_vcrsp and fcr31 .expected for two operand overlaps and one product, all recorded
 * on a PSP. A row is one instruction with the prefix words in force before it, the operands in
 * C000, C100, C110 and C200, and the C000 the PSP printed. A PR_STOP row keeps the recorded word of a form
 * with no known rule, which the interpreter refuses with no state change; the
 * generated body's stop on the same prefixes is compared in check_alias_edge_sweep(). */
enum { PR_BOTH, PR_ROUTED, PR_STOP };
typedef struct {
    const char *label;
    uint32_t w, sp, tp, dp;
    int in, how;
    uint32_t want[4];
} PrefixRow;

/* Two results extended by rule: vsat1.q keeps the D prefix's write mask, and a constant lane of vabs.q takes
 * the constant that the abs bit selects, 3 for 0 and 1/3 for 1 (PSP-VFPU-PREFIX-003 records both at .t).
 * C000 before, C100 = S, C000 after. */
/* Run one word through sr_vfpu_interp and, where the generated code emits it, through its body. Both must end in
 * `expect`, prefixes consumed. */
static int prefix_rule_cell(const char *label, uint32_t w, const CpuState *before, const CpuState *expect) {
    CpuState interp = *before, aot = *before;
    int body = -1;
    for (int i = 0; i < OVERLAP_DIFF_NCASES && body < 0; i++)
        if (overlap_diff_cases[i].w == w) body = i;
    const int kind = sr_vfpu_interp(&interp, w);
    int ok = kind == SR_VFPU_COMPUTE && memcmp(&interp, expect, sizeof(*expect)) == 0 && body >= 0;
    if (body >= 0) {
        overlap_diff_run_codegen(&aot, body);
        aot.pc = interp.pc;     /* a routed body names its address before it calls the interpreter */
        ok &= memcmp(&aot, expect, sizeof(*expect)) == 0;
    }
    g_checks++;
    if (ok) return 0;
    g_failures++;
    fprintf(stderr, "FAIL: %s word 0x%08x S=0x%05x T=0x%05x D=0x%03x kind=%d", label, w, before->vfpuCtrl[0],
            before->vfpuCtrl[1], before->vfpuCtrl[2], kind);
    for (int i = 32; i < 48; i++)
        if (interp.vi[i] != expect->vi[i] || aot.vi[i] != expect->vi[i])
            fprintf(stderr, " v%d want=%08x interp=%08x aot=%08x", i, expect->vi[i], interp.vi[i], aot.vi[i]);
    fprintf(stderr, "\n");
    return 1;
}

static const uint32_t prefix_rule_size[4] = {0u, 0x80u, 0x8000u, 0x8080u};     /* .s, .p, .t, .q */

/* The +0 rule from PSP-VFPU-PREFIX-003 and -004, extended to the other widths and conditions. Each lane
 * in turn names a register past the width, in S and in T, with its negate bit clear and set. It must be +0, and
 * every other lane what the form gives without a prefix. D is C200 or M200, S C000 or M000, T C100; vcmov reads D
 * as T. */
static int check_lane_past_width_is_zero(void) {
    enum { S_ONLY = 1, S_AND_T = 2 };
    static const struct { const char *name; uint32_t w; int operands, matrix; } forms[] = {
        {"vsub", 0x60840008u, S_AND_T, 0}, {"vmul", 0x64040008u, S_AND_T, 0}, {"vscl", 0x65040008u, S_ONLY, 0},
        {"vmov", 0xd0000008u, S_ONLY, 0}, {"vabs", 0xd0010008u, S_ONLY, 0}, {"vneg", 0xd0020008u, S_ONLY, 0},
        {"vsat0", 0xd0040008u, S_ONLY, 0}, {"vsat1", 0xd0050008u, S_ONLY, 0},
        {"vmin", 0x6d040008u, S_AND_T, 0}, {"vmax", 0x6d840008u, S_AND_T, 0}, {"vscmp", 0x6e840008u, S_AND_T, 0},
        {"vsge", 0x6f040008u, S_AND_T, 0}, {"vslt", 0x6f840008u, S_AND_T, 0},
        {"vcmovt, condition 1", 0xd2a10008u, S_AND_T, 0}, {"vcmovf, condition 1", 0xd2a90008u, S_AND_T, 0},
        {"vcmovt, condition 6", 0xd2a60008u, S_AND_T, 0}, {"vcmovf, condition 6", 0xd2ae0008u, S_AND_T, 0},
        {"vmscl", 0xf2040008u, S_ONLY, 1}, {"vmmov", 0xf3800008u, S_ONLY, 1},
    };
    static const float s_lanes[4] = {2.5f, -1.5f, 3.25f, -4.75f}, t_lanes[4] = {-2.0f, 6.0f, 1.25f, -8.0f};
    static const uint32_t conditions[3] = {0x00u, 0x3fu, 0x15u};
    int bad = 0;
    for (size_t f = 0; f < sizeof(forms) / sizeof(forms[0]); f++)
        for (int n = 1 + forms[f].matrix; n <= 3; n++) {
            const uint32_t w = forms[f].w | prefix_rule_size[n - 1];
            const int last = forms[f].matrix ? 32 + 4 * (n - 1) : 32;
            for (int set = 0; set < 9; set++) {       /* two signs and an infinite T, under three VFPU_CC */
                CpuState start, plain;
                setup_identity_compute(&start);
                for (int i = 0; i < 16; i++) {
                    start.v[i] = set % 3 == 1 ? -s_lanes[i & 3] : s_lanes[i & 3];
                    start.v[16 + i] = set % 3 == 1 ? -t_lanes[i & 3] : t_lanes[i & 3];
                    if (set % 3 == 2) start.vi[16 + i] = 0x7f800000u;
                    start.v[32 + i] = 7.0f;
                }
                start.vfpuCtrl[3] = conditions[set / 3];
                plain = start;
                bad |= sr_vfpu_interp(&plain, w) != SR_VFPU_COMPUTE;
                for (int operand = 0; operand < forms[f].operands; operand++)
                    for (int lane = 0; lane < n; lane++)
                        for (uint32_t past = (uint32_t)n; past < 4u; past++)
                            for (uint32_t negate = 0; negate < 2u; negate++) {
                                CpuState before = start, expect = plain;
                                before.vfpuCtrl[operand] = (0xe4u & ~(3u << (2 * lane))) | (past << (2 * lane)) |
                                                           (negate << (16 + lane));
                                expect.vi[last + lane] = 0u;
                                bad |= prefix_rule_cell(forms[f].name, w, &before, &expect);
                            }
            }
        }
    return bad;
}

/* A constant lane where a form chooses the constant itself. vabs takes the one its abs bit selects, 3 for 0 to 1/6 for
 * 1/2, under the prefix's negate (PSP-VFPU-PREFIX-003 at .t; the other widths by the same rule, as PPSSPP has it).
 * vscl and the last column of vmscl read T by the scalar's own row, so a constant there is entry `row` of the table
 * whatever the swizzle says (PSP-VFPU-PREFIX-002 to -004). */
static int check_prefix_constants_a_form_selects(void) {
    static const uint32_t constants[8] = {0x00000000u, 0x3f800000u, 0x40000000u, 0x3f000000u,
                                          0x40400000u, 0x3eaaaaabu, 0x3e800000u, 0x3e2aaaabu};
    int bad = 0;
    for (int n = 1; n <= 4; n++)
        for (int lane = 0; lane < n; lane++)
            for (uint32_t fields = 0; fields < 16u; fields++) {
                const uint32_t swizzle = fields & 3u, absolute = (fields >> 2) & 1u, negate = fields >> 3;
                const uint32_t prefix = (0xe4u & ~(3u << (2 * lane))) | (swizzle << (2 * lane)) |
                                        (absolute << (8 + lane)) | (0x1000u << lane) | (negate << (16 + lane));
                CpuState before, expect;
                setup_identity_compute(&before);
                for (int i = 0; i < 16; i++) {
                    before.v[i] = 1.0f;
                    before.v[16 + i] = 5.0f + (float)i;
                    before.v[32 + i] = 7.0f;
                }
                before.vfpuCtrl[0] = prefix;
                expect = before;
                expect.vfpuCtrl[0] = 0xe4u;
                for (int i = 0; i < n; i++) expect.v[32 + i] = 1.0f;
                expect.vi[32 + lane] = constants[4u + swizzle] ^ (negate << 31);
                bad |= prefix_rule_cell("vabs of a constant", 0xd0010008u | prefix_rule_size[n - 1], &before, &expect);
                before.vfpuCtrl[0] = 0xe4u;
                before.vfpuCtrl[1] = prefix;
                for (int row = 0; row < 4; row++)
                    for (int matrix = 0; matrix < (n > 1 ? 2 : 1); matrix++) {
                        const uint32_t w = (matrix ? 0xf2040008u : 0x65040008u) | ((uint32_t)row << 21) |
                                           prefix_rule_size[n - 1];
                        const int columns = matrix ? n : 1, last = 32 + 4 * (columns - 1);
                        expect = before;
                        expect.vfpuCtrl[1] = 0xe4u;
                        for (int c = 0; c < columns; c++)
                            for (int i = 0; i < n; i++) expect.v[32 + 4 * c + i] = 5.0f + (float)row;
                        expect.vi[last + lane] = constants[(uint32_t)row + 4u * absolute] ^ (negate << 31);
                        bad |= prefix_rule_cell(matrix ? "vmscl, constant in T" : "vscl, constant in T", w, &before,
                                                &expect);
                    }
            }
    return bad;
}

/* PSP-VFPU-PREFIX-004: the lane past the width joins the sum when both operands fill it. */
static int check_transform_lane_past_width(void) {
    CpuState before, expect;
    setup_identity_compute(&before);
    for (int i = 0; i < 48; i++) before.v[i] = 1.0f + (float)(i % 4);
    before.vfpuCtrl[0] = before.vfpuCtrl[1] = 0x08064u;     /* [x, y, z, 1] */
    expect = before;
    expect.vfpuCtrl[0] = expect.vfpuCtrl[1] = 0xe4u;
    expect.v[32] = expect.v[33] = 14.0f;            /* 1 + 4 + 9 */
    expect.v[34] = 15.0f;                           /* and 1 * 1 */
    return prefix_rule_cell("vtfm3.t, a constant past the width", 0xf1048008u, &before, &expect);
}

static int check_prefixes_extended_by_rule(void) {
    static const uint32_t src[4] = {0x40200000u, 0xc0200000u, 0xbf000000u, 0xc0900000u};
    static const struct { const char *form; uint32_t sp, dp, want[4]; } rows[2] = {
        {"prefix-d0058480", 0xe4u, 0xa00u, {0x3f800000u, 0x42000000u, 0xbf000000u, 0x42000000u}}, /* vsat1.q */
        {"prefix-d0018480", 0x32e4u, 0u, {0x40400000u, 0x3eaaaaabu, 0x3f000000u, 0x40900000u}},   /* vabs.q */
    };
    int bad = 0;
    for (int r = 0; r < 2; r++) {
        uint8_t di[4], si[4];
        CpuState before, expect;
        setup_identity_compute(&before);
        vreg_idx(0x00, 4, di);
        vreg_idx(0x04, 4, si);
        for (int i = 0; i < 4; i++) {
            before.vi[di[i]] = 0x42000000u;
            before.vi[si[i]] = src[i];
        }
        expect = before;
        for (int i = 0; i < 4; i++) expect.vi[di[i]] = rows[r].want[i];
        before.vfpuCtrl[0] = rows[r].sp;
        before.vfpuCtrl[2] = rows[r].dp;
        bad |= psp_autotest_cell("prefix rule, not recorded", rows[r].form, 0u, &before, &expect);
    }
    return bad;
}

static int check_pspautotests_prefixes(void) {
    /* C000, C100, C110, C200 before the instruction. */
    static const uint32_t in[17][4][4] = {
        {{0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x3fc00000u, 0xc0200000u, 0x40600000u, 0xc0900000u},
         {0x41200000u, 0x41a00000u, 0x41f00000u, 0x42200000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x3fc00000u, 0xc0200000u, 0x40600000u, 0xc0900000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x7fc00000u, 0xffc00000u, 0x7f800000u, 0xff800000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x3fc00000u, 0xc0200000u, 0x40600000u, 0xc0900000u},
         {0x3fc00000u, 0xc0200000u, 0x40600000u, 0xc0900000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x7fc00000u, 0xffc00000u, 0x7f800000u, 0xff800000u},
         {0x3fc00000u, 0xc0200000u, 0x40600000u, 0xc0900000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x42280000u, 0x422c0000u, 0x42300000u, 0x42340000u},
         {0x3fc00000u, 0xc0200000u, 0x40600000u, 0xc0900000u},
         {0x3fc00000u, 0xc0200000u, 0x40600000u, 0xc0900000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x80000000u, 0x000116c2u, 0x800116c2u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x3f800000u, 0xbf800000u, 0x3f800001u, 0xbf800001u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x3fc00000u, 0xc0200000u, 0x40600000u, 0xc0900000u},
         {0x41200000u, 0x41a00000u, 0x41f00000u, 0x42200000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x3f800000u, 0x40000000u, 0x40400000u, 0x41100000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x40a00000u}},
        {{0x42280000u, 0x422c0000u, 0x42300000u, 0x42340000u},
         {0x3fc00000u, 0x8040c0ffu, 0x00010203u, 0x7f80ff01u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x3e99999au, 0x3f800000u, 0x40000000u, 0x40400000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x7f800001u, 0x3e99999au, 0x40000000u, 0x40400000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x7f800001u, 0x3f800000u, 0x3e99999au, 0x40400000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x7f800001u, 0x3f800000u, 0x40000000u, 0x3e99999au},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u},
         {0x42ca0000u, 0x42cc0000u, 0x42ce0000u, 0x42d00000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {{0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
         {0x00800000u, 0x80ffffffu, 0x00400000u, 0x80000001u},
         {0x3f000000u, 0x3f000000u, 0x3f800000u, 0x3f800000u},
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
    };
    /* prefix_consume.c fills the rest of M100 too, which its matrix rows (operand set 0) read. */
    static const uint32_t m100_rest[2][4] = {
        {0x3e800000u, 0x3f000000u, 0x3f400000u, 0x3fa00000u},
        {0x42c80000u, 0x43480000u, 0x43960000u, 0x43c80000u}};
    static const PrefixRow rows[] = {
        /* prefix_consume.expected */
        {"vadd.q", 0x60058480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vadd.s", 0x60050400u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vadd.p", 0x60050480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vsub.q", 0x60858480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vmul.q", 0x64058480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vdiv.q", 0x63858480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3e19999au, 0xbe000000u, 0x3deeeeefu, 0x00000000u}},
        {"vmin.q", 0x6d058480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vmax.q", 0x6d858480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x3f000000u, 0x3f800000u, 0x00000000u}},
        {"vscl.q", 0x65058480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vdot.q", 0x64858480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vhdp.q", 0x66058480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vcrs.t", 0x66858400u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vcrsp.t", 0xf2858400u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0xc3110000u, 0xc1200000u, 0x00000000u, 0x00000000u}},
        {"vqmul.q", 0xf2858480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0xc3020000u, 0xc3480000u, 0x42700000u, 0x00000000u}},
        {"vmov.q", 0xd0008480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vneg.q", 0xd0028480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vabs.q", 0xd0018480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vsat0.q", 0xd0048480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vsat1.q", 0xd0058480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0xbf800000u, 0x3f800000u, 0xbf800000u}},
        {"vzero.q", 0xd0068080u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vone.q", 0xd0078080u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vidt.q", 0xd0038080u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vcst.q", 0xd0698080u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {"vrcp.q", 0xd0108480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0x00000000u}},
        {"vrsq.q", 0xd0118480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f5105ecu, 0xff800001u, 0x3f08d674u, 0x00000000u}},
        {"vsin.q", 0xd0128480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f3504f0u, 0x3f3504f0u, 0xbf3504f0u, 0x00000000u}},
        {"vcos.q", 0xd0138480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0xbf3504f0u, 0xbf3504f0u, 0x3f3504f0u, 0x00000000u}},
        {"vexp2.q", 0xd0148480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x403504f0u, 0x3e3504f0u, 0x413504f0u, 0x00000000u}},
        {"vlog2.q", 0xd0158480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f15c018u, 0x7f800001u, 0x3fe75768u, 0x00000000u}},
        {"vsqrt.q", 0xd0168480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f9cc470u, 0x7f800001u, 0x3fef7750u, 0x00000000u}},
        {"vasin.q", 0xd0178480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x7f800001u, 0xff800001u, 0x7f800001u, 0x00000000u}},
        {"vnrcp.q", 0xd0188480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0xbf2aaaa8u, 0x3eccccccu, 0xbe924924u, 0x00000000u}},
        {"vnsin.q", 0xd01a8480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0xbf3504f0u, 0xbf3504f0u, 0x3f3504f0u, 0x00000000u}},
        {"vrexp2.q", 0xd01c8480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3eb504f0u, 0x40b504f0u, 0x3db504f0u, 0x00000000u}},
        {"vsgn.q", 0xd04a8480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_ROUTED,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vocp.q", 0xd0448480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vsocp.p", 0xd0450480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u}},
        {"vbfy1.q", 0xd0428480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_ROUTED,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vbfy2.q", 0xd0438480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_ROUTED,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vavg.q", 0xd0478480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_ROUTED,
         {0x3f000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vfad.q", 0xd0468480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_ROUTED,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vf2iz.q", 0xd2208480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000002u, 0xffffffffu, 0x00000004u, 0xfffffffdu}},
        {"vf2in.q 2", 0xd2028480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x0000000au, 0xfffffffau, 0x00000012u, 0xfffffff2u}},
        {"vi2f.q", 0xd2808480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vf2h.q", 0xd0328480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_ROUTED,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vh2f.p", 0xd0330480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u}},
        {"vi2c.q", 0xd03d8480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vi2s.q", 0xd03f8480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vc2i.s", 0xd0390400u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_STOP,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vs2i.p", 0xd03b0480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u}},
        {"vi2uc.q", 0xd03c8480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00810080u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vi2us.q", 0xd03e8480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00008040u, 0x00008120u, 0x00000000u, 0x00000000u}},
        {"vuc2ifs.s", 0xd0380400u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_STOP,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vus2i.p", 0xd03a0480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x20100000u, 0x00000000u, 0x3f800000u}},
        {"vsge.q", 0x6f058480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vslt.q", 0x6f858480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u}},
        {"vcmp.q", 0x6c058482u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vrot.q", 0xf3a08480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0xbf3504f0u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vmmov.q", 0xf3808480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3fc00000u, 0xc0200000u, 0x40600000u, 0xc0900000u}},
        {"vmzero.q", 0xf3868080u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vmidt.q", 0xf3838080u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vmscl.q", 0xf2058480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x41700000u, 0xc1c80000u, 0x420c0000u, 0xc2340000u}},
        {"vmmul.q", 0xf004a480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0xc3ebf000u, 0xc46e0000u, 0xc4b12400u, 0xc4edcc00u}},
        {"vtfm4.q", 0xf1858480u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0xc2dc0000u, 0x453b8000u, 0x42aa0000u, 0x00000000u}},
        {"vhtfm4.q", 0xf1858400u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x42830000u, 0x44b40000u, 0x42110000u, 0x00000000u}},
        {"vtfm3.t", 0xf1058400u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x428c0000u, 0x44af0000u, 0x00000000u, 0x00000000u}},
        {"vwbn.s", 0xd30a0400u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vsbn.s", 0x61050400u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vsbz.s", 0xd0360400u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vlgb.s", 0xd0370400u, 0xf00b1u, 0x0f40du, 0x055u, 0, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        /* prefix_sat.expected */
        {"vrcp.q plain", 0xd0108480u, 0x000e4u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q s[.,.,.,w]", 0xd0108480u, 0x000e4u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q s[.,.,.,x]", 0xd0108480u, 0x00024u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q s[.,.,.,-z]", 0xd0108480u, 0x800a4u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q s[.,.,.,|y|]", 0xd0108480u, 0x00864u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q s[.,.,.,0]", 0xd0108480u, 0x08024u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q s[.,.,.,1]", 0xd0108480u, 0x08064u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q s[.,.,.,-1]", 0xd0108480u, 0x88064u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q s[.,.,.,2]", 0xd0108480u, 0x080a4u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q s[-y,-x,-w,-z]", 0xd0108480u, 0xf00b1u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0x00000000u}},
        {"vrcp.q t[0,0,0,0]", 0xd0108480u, 0x000e4u, 0x0f000u, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q t[1,1,1,1]", 0xd0108480u, 0x000e4u, 0x0f055u, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q t[1,1/2,3,0]", 0xd0108480u, 0x000e4u, 0x0f40du, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q t[w,z,y,x]", 0xd0108480u, 0x000e4u, 0x0001bu, 0x000u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q d[0:1 x4]", 0xd0108480u, 0x000e4u, 0x000e4u, 0x055u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0x00000000u}},
        {"vrcp.q d[-1:1 x4]", 0xd0108480u, 0x000e4u, 0x000e4u, 0x0ffu, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q d[.,.,.,m]", 0xd0108480u, 0x000e4u, 0x000e4u, 0x800u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xbe638e38u}},
        {"vrcp.q d[0:1,.,.,.]", 0xd0108480u, 0x000e4u, 0x000e4u, 0x001u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0x00000000u}},
        {"vrcp.q s[-y,-x,-w,-z] t[1,1/2,3,0] d[0:1]", 0xd0108480u, 0xf00b1u, 0x0f40du, 0x055u, 1, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0x00000000u}},
        {"vsin.q s[.,.,.,|y|]", 0xd0128480u, 0x00864u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f3504f0u, 0x3f3504f0u, 0xbf3504f0u, 0xbf3504f0u}},
        {"vsin.q d[0:1 x4]", 0xd0128480u, 0x000e4u, 0x000e4u, 0x055u, 1, PR_BOTH,
         {0x3f3504f0u, 0x3f3504f0u, 0xbf3504f0u, 0x00000000u}},
        {"vsqrt.q s[-y,-x,-w,-z]", 0xd0168480u, 0xf00b1u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f9cc470u, 0x7f800001u, 0x3fef7750u, 0x00000000u}},
        {"vsqrt.q d[0:1 x4]", 0xd0168480u, 0x000e4u, 0x000e4u, 0x055u, 1, PR_BOTH,
         {0x3f9cc470u, 0x7f800001u, 0x3fef7750u, 0x7f800001u}},
        {"vsqrt.q s[-y,-x,-w,-z] t[1,1/2,3,0] d[0:1]", 0xd0168480u, 0xf00b1u, 0x0f40du, 0x055u, 1, PR_BOTH,
         {0x3f9cc470u, 0x7f800001u, 0x3fef7750u, 0x00000000u}},
        {"vlog2.q s[-y,-x,-w,-z]", 0xd0158480u, 0xf00b1u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x3f15c018u, 0x7f800001u, 0x3fe75768u, 0x00000000u}},
        {"vlog2.q d[0:1 x4]", 0xd0158480u, 0x000e4u, 0x000e4u, 0x055u, 1, PR_BOTH,
         {0x3f15c018u, 0x7f800001u, 0x3fe75768u, 0x7f800001u}},
        {"vlog2.q s[-y,-x,-w,-z] t[1,1/2,3,0] d[0:1]", 0xd0158480u, 0xf00b1u, 0x0f40du, 0x055u, 1, PR_BOTH,
         {0x3f15c018u, 0x7f800001u, 0x3fe75768u, 0x00000000u}},
        {"vexp2.q s[-y,-x,-w,-z]", 0xd0148480u, 0xf00b1u, 0x000e4u, 0x000u, 1, PR_BOTH,
         {0x403504f0u, 0x3e3504f0u, 0x413504f0u, 0x00000000u}},
        {"vexp2.q d[0:1 x4]", 0xd0148480u, 0x000e4u, 0x000e4u, 0x055u, 1, PR_BOTH,
         {0x403504f0u, 0x3e3504f0u, 0x413504f0u, 0x3d3504f0u}},
        {"vexp2.q s[-y,-x,-w,-z] t[1,1/2,3,0] d[0:1]", 0xd0148480u, 0xf00b1u, 0x0f40du, 0x055u, 1, PR_BOTH,
         {0x403504f0u, 0x3e3504f0u, 0x413504f0u, 0x00000000u}},
        {"vsin.q d[0:1 x4] [special]", 0xd0128480u, 0x000e4u, 0x000e4u, 0x055u, 2, PR_BOTH,
         {0x7f800001u, 0xff800001u, 0x7f800001u, 0xff800001u}},
        {"vsin.q d[-1:1 x4] [special]", 0xd0128480u, 0x000e4u, 0x000e4u, 0x0ffu, 2, PR_BOTH,
         {0x7f800001u, 0xff800001u, 0x7f800001u, 0xff800001u}},
        {"vsin.q d[.,.,.,m] [special]", 0xd0128480u, 0x000e4u, 0x000e4u, 0x800u, 2, PR_BOTH,
         {0x7f800001u, 0xff800001u, 0x7f800001u, 0xff800001u}},
        {"vsin.q d[0:1,.,.,.] [special]", 0xd0128480u, 0x000e4u, 0x000e4u, 0x001u, 2, PR_BOTH,
         {0x7f800001u, 0xff800001u, 0x7f800001u, 0xff800001u}},
        {"vdiv.q plain", 0x63858480u, 0x000e4u, 0x000e4u, 0x000u, 3, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {"vdiv.q s[.,.,.,x]", 0x63858480u, 0x00024u, 0x000e4u, 0x000u, 3, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {"vdiv.q s[.,.,.,2]", 0x63858480u, 0x080a4u, 0x000e4u, 0x000u, 3, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {"vdiv.q s[-y,-x,-w,-z]", 0x63858480u, 0xf00b1u, 0x000e4u, 0x000u, 3, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u}},
        {"vdiv.q t[0,0,0,0]", 0x63858480u, 0x000e4u, 0x0f000u, 0x000u, 3, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0xff800000u}},
        {"vdiv.q t[1,1,1,1]", 0x63858480u, 0x000e4u, 0x0f055u, 0x000u, 3, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0xc0900000u}},
        {"vdiv.q t[1,1/2,3,0]", 0x63858480u, 0x000e4u, 0x0f40du, 0x000u, 3, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0xc0900000u}},
        {"vdiv.q t[w,z,y,x]", 0x63858480u, 0x000e4u, 0x0001bu, 0x000u, 3, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u}},
        {"vdiv.q d[0:1 x4]", 0x63858480u, 0x000e4u, 0x000e4u, 0x055u, 3, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {"vdiv.q d[.,.,.,m]", 0x63858480u, 0x000e4u, 0x000e4u, 0x800u, 3, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {"vdiv.q s[-y,-x,-w,-z] t[1,1/2,3,0] d[0:1]", 0x63858480u, 0xf00b1u, 0x0f40du, 0x055u, 3, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u}},
        {"vdiv.q t[0,0,0,0] [special]", 0x63858480u, 0x000e4u, 0x0f000u, 0x000u, 4, PR_BOTH,
         {0x7f800001u, 0x7f800001u, 0x7f800000u, 0xff800000u}},
        {"vrcp.q s[-y,-x,-w,-z] marked", 0xd0108480u, 0xf00b1u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0x00000000u}},
        {"vsin.q s[-y,-x,-w,-z] marked", 0xd0128480u, 0xf00b1u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x3f3504f0u, 0x3f3504f0u, 0xbf3504f0u, 0x00000000u}},
        {"vrcp.s s[y,y,y,y] marked", 0xd0100400u, 0x00055u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x00000000u, 0x422c0000u, 0x42300000u, 0x42340000u}},
        {"vrcp.p s[z,w,x,y] marked", 0xd0100480u, 0x0004eu, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x3f2aaaa8u, 0x00000000u, 0x42300000u, 0x42340000u}},
        {"vrcp.t s[x,y,w,z] marked", 0xd0108400u, 0x000b4u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0x42340000u}},
        {"vadd.s s[y,y,y,y] marked", 0x60050400u, 0x00055u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x00000000u, 0x422c0000u, 0x42300000u, 0x42340000u}},
        {"vadd.p s[z,w,x,y] marked", 0x60050480u, 0x0004eu, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x42300000u, 0x42340000u}},
        {"vadd.p s[x,w,x,y] marked", 0x60050480u, 0x0004cu, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x40400000u, 0x00000000u, 0x42300000u, 0x42340000u}},
        {"vadd.t s[w,y,z,x] marked", 0x60058400u, 0x00027u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x00000000u, 0xc0a00000u, 0x40e00000u, 0x42340000u}},
        {"vdiv.q s[-y,-x,-w,-z] marked", 0x63858480u, 0xf00b1u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u}},
        {"vmul.q s[-y,-x,-w,-z] marked", 0x64058480u, 0xf00b1u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x40700000u, 0x40700000u, 0x417c0000u, 0x417c0000u}},
        {"vrcp.q s[-x,y,z,w] marked", 0xd0108480u, 0x100e4u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0x3e638e38u}},
        {"vrcp.q s[|x|,y,z,w] marked", 0xd0108480u, 0x001e4u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0x3e638e38u}},
        {"vrcp.q s[2,y,z,w] marked", 0xd0108480u, 0x010e6u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0x3f000000u}},
        {"vrcp.q s[-1/2,y,z,w] marked", 0xd0108480u, 0x110e7u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x3f2aaaa8u, 0xbeccccccu, 0x3e924924u, 0xc0000000u}},
        {"vdiv.q s[-x,y,z,w] marked", 0x63858480u, 0x100e4u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0xbf800000u}},
        {"vdiv.q s[2,y,z,w] marked", 0x63858480u, 0x010e6u, 0x000e4u, 0x000u, 5, PR_BOTH,
         {0x3f800000u, 0x3f800000u, 0x3f800000u, 0xbee38e39u}},
        {"vadd.q ith d[0:1] nan,-nan,inf,-inf", 0x60058480u, 0x000e4u, 0x000e4u, 0x055u, 2, PR_BOTH,
         {0x7f800001u, 0x7f800001u, 0x3f800000u, 0x00000000u}},
        {"vadd.q ith d[0:1] 0,-0,denorm,-denorm", 0x60058480u, 0x000e4u, 0x000e4u, 0x055u, 6, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vadd.q ith d[0:1] 1,-1,1+,-1-", 0x60058480u, 0x000e4u, 0x000e4u, 0x055u, 7, PR_BOTH,
         {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vadd.q ith d[-1:1] nan,-nan,inf,-inf", 0x60058480u, 0x000e4u, 0x000e4u, 0x0ffu, 2, PR_BOTH,
         {0x7f800001u, 0x7f800001u, 0x3f800000u, 0xbf800000u}},
        {"vadd.q ith d[-1:1] 0,-0,denorm,-denorm", 0x60058480u, 0x000e4u, 0x000e4u, 0x0ffu, 6, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vadd.q ith d[-1:1] 1,-1,1+,-1-", 0x60058480u, 0x000e4u, 0x000e4u, 0x0ffu, 7, PR_BOTH,
         {0x3f800000u, 0xbf800000u, 0x3f800000u, 0xbf800000u}},
        /* prefix_ctrl.expected */
        {"vadd.s [y,y,y,y]", 0x60050400u, 0x00055u, 0x000e4u, 0x000u, 8, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vadd.s [w,w,w,w]", 0x60050400u, 0x000ffu, 0x000e4u, 0x000u, 8, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vadd.s [-|w|,x,x,x]", 0x60050400u, 0x10103u, 0x000e4u, 0x000u, 8, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vadd.p [z,w,x,y]", 0x60050480u, 0x0004eu, 0x000e4u, 0x000u, 8, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vadd.p [w,z,y,x]", 0x60050480u, 0x0001bu, 0x000e4u, 0x000u, 8, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vadd.t [w,w,w,x]", 0x60058400u, 0x0003fu, 0x000e4u, 0x000u, 8, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vadd.t [x,y,z,-w]", 0x60058400u, 0x800e4u, 0x000e4u, 0x000u, 8, PR_BOTH,
         {0x41380000u, 0x418c0000u, 0x42060000u, 0x00000000u}},
        {"vadd.p [x,y,-z,|w|]", 0x60050480u, 0x408e4u, 0x000e4u, 0x000u, 8, PR_BOTH,
         {0x41380000u, 0x418c0000u, 0x00000000u, 0x00000000u}},
        /* prefix_lanes.expected */
        {"vdot.t", 0x64888400u, 0x000e4u, 0x000e4u, 0x000u, 9, PR_BOTH,
         {0x40c00000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vdot.q", 0x64888480u, 0x000e4u, 0x000e4u, 0x000u, 9, PR_BOTH,
         {0x424c0000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vdot.t s=[x,y,z,3] t=[x,y,z,1/2]", 0x64888400u, 0x08824u, 0x080e4u, 0x000u, 9, PR_BOTH,
         {0x40f00000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vdot.t s=[x,y,z,1] t=[x,y,z,1]", 0x64888400u, 0x08064u, 0x08064u, 0x000u, 9, PR_BOTH,
         {0x40e00000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vdot.t s=[x,y,z,3]", 0x64888400u, 0x08824u, 0x000e4u, 0x000u, 9, PR_BOTH,
         {0x40c00000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vdot.t t=[x,y,z,1/2]", 0x64888400u, 0x000e4u, 0x080e4u, 0x000u, 9, PR_BOTH,
         {0x40c00000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vdot.t s=[x,y,z,w] t=[x,y,z,w]", 0x64888400u, 0x000e4u, 0x000e4u, 0x000u, 9, PR_BOTH,
         {0x40c00000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vdot.t s=[-x,y,z,w]", 0x64888400u, 0x100e4u, 0x000e4u, 0x000u, 9, PR_BOTH,
         {0x40800000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vdot.p s=[x,y,3,1/2] t=[x,y,2,1]", 0x64880480u, 0x0c4c4u, 0x0c064u, 0x000u, 9, PR_BOTH,
         {0x41180000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vdot.s s=[x,3,1/2,2] t=[x,1/2,1,1]", 0x64880400u, 0x0e2b0u, 0x0e05cu, 0x000u, 9, PR_BOTH,
         {0x40a00000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vhdp.t", 0x66088400u, 0x000e4u, 0x000e4u, 0x000u, 9, PR_BOTH,
         {0x40800000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vhdp.t s=[x,y,z,3] t=[x,y,z,1/2]", 0x66088400u, 0x08824u, 0x080e4u, 0x000u, 9, PR_BOTH,
         {0x40b00000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vfad.t", 0xd0468400u, 0x000e4u, 0x000e4u, 0x000u, 9, PR_ROUTED,
         {0x40c00000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vfad.t s=[x,y,z,3]", 0xd0468400u, 0x08824u, 0x000e4u, 0x000u, 9, PR_ROUTED,
         {0x41100000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vavg.t s=[x,y,z,3]", 0xd0478400u, 0x08824u, 0x000e4u, 0x000u, 9, PR_ROUTED,
         {0x40400000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vdet.p", 0x67080480u, 0x000e4u, 0x000e4u, 0x000u, 9, PR_BOTH,
         {0xbf800000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        {"vdet.p s=[x,y,3,1/2] t=[x,y,2,1]", 0x67080480u, 0x0c4c4u, 0x0c064u, 0x000u, 9, PR_BOTH,
         {0x40b00000u, 0x00000000u, 0x00000000u, 0x00000000u}},
        /* prefix_unpack.expected */
        {"vuc2ifs.s", 0xd0380400u, 0x000e4u, 0x000e4u, 0x000u, 10, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x60606060u, 0x1f9f9f9fu}},
        {"vuc2ifs.s s[x]", 0xd0380400u, 0x000e4u, 0x000e4u, 0x000u, 10, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x60606060u, 0x1f9f9f9fu}},
        {"vuc2ifs.s s[-x]", 0xd0380400u, 0x100e4u, 0x000e4u, 0x000u, 10, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x60606060u, 0x5fdfdfdfu}},
        {"vuc2ifs.s s[|x|]", 0xd0380400u, 0x001e4u, 0x000e4u, 0x000u, 10, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x60606060u, 0x1f9f9f9fu}},
        {"vuc2ifs.s s[1]", 0xd0380400u, 0x010e5u, 0x000e4u, 0x000u, 10, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x40404040u, 0x1f9f9f9fu}},
        {"vuc2ifs.s s[2]", 0xd0380400u, 0x010e6u, 0x000e4u, 0x000u, 10, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x20202020u}},
        {"vuc2ifs.s s[y]", 0xd0380400u, 0x000e5u, 0x000e4u, 0x000u, 10, PR_STOP,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x20202020u}},
        {"vuc2ifs.s s[-y,-x,-w,-z]", 0xd0380400u, 0xf00b1u, 0x000e4u, 0x000u, 10, PR_STOP,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x20202020u}},
        {"vuc2ifs.s s[w]", 0xd0380400u, 0x000e7u, 0x000e4u, 0x000u, 10, PR_STOP,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x20202020u}},
        {"vuc2ifs.s t[1,1/2,3,0]", 0xd0380400u, 0x000e4u, 0x0f40du, 0x000u, 10, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x60606060u, 0x1f9f9f9fu}},
        {"vuc2ifs.s d[0:1 x4]", 0xd0380400u, 0x000e4u, 0x000e4u, 0x055u, 10, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x3f800000u, 0x1f9f9f9fu}},
        {"vuc2ifs.s d[-1:1 x4]", 0xd0380400u, 0x000e4u, 0x000e4u, 0x0ffu, 10, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x3f800000u, 0x1f9f9f9fu}},
        {"vuc2ifs.s d[m,,m,]", 0xd0380400u, 0x000e4u, 0x000e4u, 0x500u, 10, PR_BOTH,
         {0x42280000u, 0x00000000u, 0x42300000u, 0x1f9f9f9fu}},
        {"vuc2ifs.s d[0:1,,,]", 0xd0380400u, 0x000e4u, 0x000e4u, 0x001u, 10, PR_BOTH,
         {0x00000000u, 0x00000000u, 0x60606060u, 0x1f9f9f9fu}},
        {"vuc2ifs.s s[-y..] t[..] d[0:1]", 0xd0380400u, 0xf00b1u, 0x0f40du, 0x055u, 10, PR_STOP,
         {0x00000000u, 0x00000000u, 0x3f800000u, 0x1f9f9f9fu}},
        {"vc2i.s", 0xd0390400u, 0x000e4u, 0x000e4u, 0x000u, 10, PR_ROUTED,
         {0x00000000u, 0x00000000u, 0xc0000000u, 0x3f000000u}},
        {"vc2i.s s[-x]", 0xd0390400u, 0x100e4u, 0x000e4u, 0x000u, 10, PR_ROUTED,
         {0x00000000u, 0x00000000u, 0xc0000000u, 0xbf000000u}},
        {"vc2i.s s[y]", 0xd0390400u, 0x000e5u, 0x000e4u, 0x000u, 10, PR_STOP,
         {0x00000000u, 0x00000000u, 0xc0000000u, 0xbf000000u}},
        {"vc2i.s d[0:1 x4]", 0xd0390400u, 0x000e4u, 0x000e4u, 0x055u, 10, PR_ROUTED,
         {0x00000000u, 0x00000000u, 0x00000000u, 0x3f000000u}},
        {"vus2i.p", 0xd03a0480u, 0x000e4u, 0x000e4u, 0x000u, 10, PR_BOTH,
         {0x00000000u, 0x1fe00000u, 0x607f8000u, 0x40200000u}},
        {"vus2i.p s[-x,y]", 0xd03a0480u, 0x100e4u, 0x000e4u, 0x000u, 10, PR_BOTH,
         {0x00000000u, 0x5fe00000u, 0x607f8000u, 0x40200000u}},
        {"vus2i.p s[y,x]", 0xd03a0480u, 0x000e1u, 0x000e4u, 0x000u, 10, PR_BOTH,
         {0x607f8000u, 0x40200000u, 0x00000000u, 0x1fe00000u}},
        {"vus2i.p s[z,w]", 0xd03a0480u, 0x000eeu, 0x000e4u, 0x000u, 10, PR_STOP,
         {0x607f8000u, 0x40200000u, 0x00000000u, 0x1fe00000u}},
        {"vus2i.p s[x,z]", 0xd03a0480u, 0x000e8u, 0x000e4u, 0x000u, 10, PR_STOP,
         {0x00000000u, 0x1fe00000u, 0x00000000u, 0x1fe00000u}},
        {"vus2i.p d[0:1 x4]", 0xd03a0480u, 0x000e4u, 0x000e4u, 0x055u, 10, PR_BOTH,
         {0x00000000u, 0x1fe00000u, 0x3f800000u, 0x3f800000u}},
        {"vs2i.p", 0xd03b0480u, 0x000e4u, 0x000e4u, 0x000u, 10, PR_BOTH,
         {0x00000000u, 0x3fc00000u, 0xc0ff0000u, 0x80400000u}},
        {"vs2i.p s[-x,y]", 0xd03b0480u, 0x100e4u, 0x000e4u, 0x000u, 10, PR_BOTH,
         {0x00000000u, 0xbfc00000u, 0xc0ff0000u, 0x80400000u}},
        {"vs2i.p s[z,w]", 0xd03b0480u, 0x000eeu, 0x000e4u, 0x000u, 10, PR_STOP,
         {0x00000000u, 0xbfc00000u, 0xc0ff0000u, 0x80400000u}},
        {"vs2i.p d[0:1 x4]", 0xd03b0480u, 0x000e4u, 0x000e4u, 0x055u, 10, PR_BOTH,
         {0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u}},
        /* vrot.expected */
        {"vrot.p C000, S000, angle 0.3 == imm 0", 0xf3a00080u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x3f419e34u, 0x3ee8716cu, 0x40000000u, 0x40400000u}},
        {"vrot.p C000, S000, angle 0.3 == imm 4", 0xf3a40080u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x3f800000u, 0x3ee8716cu, 0x40000000u, 0x40400000u}},
        {"vrot.p C000, S000, angle 0.3 == imm 5", 0xf3a50080u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x3ee8716cu, 0x3f419e34u, 0x40000000u, 0x40400000u}},
        {"vrot.p C000, S000, angle 0.3 == imm 10", 0xf3aa0080u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x3ee8716cu, 0x3ee8716cu, 0x40000000u, 0x40400000u}},
        {"vrot.p C000, S000, angle 0.3 == imm 18", 0xf3b20080u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0xbee8716cu, 0x00000000u, 0x40000000u, 0x40400000u}},
        {"vrot.p C000, S000, angle 0.3 == imm 23", 0xf3b70080u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x00000000u, 0xbee8716cu, 0x40000000u, 0x40400000u}},
        {"vrot.p C000, S001, angle 0.3 == imm 0", 0xf3a02080u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x3f419e34u, 0x3ee8716cu, 0x40000000u, 0x40400000u}},
        {"vrot.p C000, S001, angle 0.3 == imm 4", 0xf3a42080u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x3f419e34u, 0x3ee8716cu, 0x40000000u, 0x40400000u}},
        {"vrot.p C000, S001, angle 0.3 == imm 5", 0xf3a52080u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x3ee8716cu, 0x3f419e34u, 0x40000000u, 0x40400000u}},
        {"vrot.p C000, S001, angle 0.3 == imm 10", 0xf3aa2080u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x3ee8716cu, 0x3ee8716cu, 0x40000000u, 0x40400000u}},
        {"vrot.p C000, S001, angle 0.3 == imm 18", 0xf3b22080u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0xbee8716cu, 0x00000000u, 0x40000000u, 0x40400000u}},
        {"vrot.p C000, S001, angle 0.3 == imm 23", 0xf3b72080u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x00000000u, 0xbee8716cu, 0x40000000u, 0x40400000u}},
        {"vrot.t C000, S000, angle 0.3 == imm 0", 0xf3a08000u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x3f419e34u, 0x3ee8716cu, 0x3ee8716cu, 0x40400000u}},
        {"vrot.t C000, S000, angle 0.3 == imm 4", 0xf3a48000u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x3f800000u, 0x3ee8716cu, 0x00000000u, 0x40400000u}},
        {"vrot.t C000, S000, angle 0.3 == imm 5", 0xf3a58000u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x3ee8716cu, 0x3f419e34u, 0x3ee8716cu, 0x40400000u}},
        {"vrot.t C000, S000, angle 0.3 == imm 10", 0xf3aa8000u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x3ee8716cu, 0x3ee8716cu, 0x3f419e34u, 0x40400000u}},
        {"vrot.t C000, S000, angle 0.3 == imm 18", 0xf3b28000u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0xbee8716cu, 0x00000000u, 0x3f419e34u, 0x40400000u}},
        {"vrot.t C000, S000, angle 0.3 == imm 23", 0xf3b78000u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x00000000u, 0xbee8716cu, 0x00000000u, 0x40400000u}},
        {"vrot.t C000, S001, angle 0.3 == imm 0", 0xf3a0a000u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x3f419e34u, 0x3ee8716cu, 0x3ee8716cu, 0x40400000u}},
        {"vrot.t C000, S001, angle 0.3 == imm 4", 0xf3a4a000u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x3f419e34u, 0x3ee8716cu, 0x00000000u, 0x40400000u}},
        {"vrot.t C000, S001, angle 0.3 == imm 5", 0xf3a5a000u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x3ee8716cu, 0x3f419e34u, 0x3ee8716cu, 0x40400000u}},
        {"vrot.t C000, S001, angle 0.3 == imm 10", 0xf3aaa000u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x3ee8716cu, 0x3ee8716cu, 0x3f419e34u, 0x40400000u}},
        {"vrot.t C000, S001, angle 0.3 == imm 18", 0xf3b2a000u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0xbee8716cu, 0x00000000u, 0x3f800000u, 0x40400000u}},
        {"vrot.t C000, S001, angle 0.3 == imm 23", 0xf3b7a000u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x00000000u, 0xbee8716cu, 0x00000000u, 0x40400000u}},
        {"vrot.t C000, S002, angle 0.3 == imm 0", 0xf3a0c000u, 0x000e4u, 0x000e4u, 0x000u, 13, PR_BOTH,
         {0x3f419e34u, 0x3ee8716cu, 0x3ee8716cu, 0x40400000u}},
        {"vrot.t C000, S002, angle 0.3 == imm 4", 0xf3a4c000u, 0x000e4u, 0x000e4u, 0x000u, 13, PR_BOTH,
         {0x3f800000u, 0x3ee8716cu, 0x00000000u, 0x40400000u}},
        {"vrot.t C000, S002, angle 0.3 == imm 5", 0xf3a5c000u, 0x000e4u, 0x000e4u, 0x000u, 13, PR_BOTH,
         {0x3ee8716cu, 0x3f419e34u, 0x3ee8716cu, 0x40400000u}},
        {"vrot.t C000, S002, angle 0.3 == imm 10", 0xf3aac000u, 0x000e4u, 0x000e4u, 0x000u, 13, PR_BOTH,
         {0x3ee8716cu, 0x3ee8716cu, 0x3f419e34u, 0x40400000u}},
        {"vrot.t C000, S002, angle 0.3 == imm 18", 0xf3b2c000u, 0x000e4u, 0x000e4u, 0x000u, 13, PR_BOTH,
         {0xbee8716cu, 0x00000000u, 0x3f800000u, 0x40400000u}},
        {"vrot.t C000, S002, angle 0.3 == imm 23", 0xf3b7c000u, 0x000e4u, 0x000e4u, 0x000u, 13, PR_BOTH,
         {0x00000000u, 0xbee8716cu, 0x00000000u, 0x40400000u}},
        {"vrot.q C000, S000, angle 0.3 == imm 0", 0xf3a08080u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x3f419e34u, 0x3ee8716cu, 0x3ee8716cu, 0x3ee8716cu}},
        {"vrot.q C000, S000, angle 0.3 == imm 4", 0xf3a48080u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x3f800000u, 0x3ee8716cu, 0x00000000u, 0x00000000u}},
        {"vrot.q C000, S000, angle 0.3 == imm 5", 0xf3a58080u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x3ee8716cu, 0x3f419e34u, 0x3ee8716cu, 0x3ee8716cu}},
        {"vrot.q C000, S000, angle 0.3 == imm 10", 0xf3aa8080u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x3ee8716cu, 0x3ee8716cu, 0x3f419e34u, 0x3ee8716cu}},
        {"vrot.q C000, S000, angle 0.3 == imm 18", 0xf3b28080u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0xbee8716cu, 0x00000000u, 0x3f419e34u, 0x00000000u}},
        {"vrot.q C000, S000, angle 0.3 == imm 23", 0xf3b78080u, 0x000e4u, 0x000e4u, 0x000u, 11, PR_BOTH,
         {0x00000000u, 0xbee8716cu, 0x00000000u, 0x3f800000u}},
        {"vrot.q C000, S001, angle 0.3 == imm 0", 0xf3a0a080u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x3f419e34u, 0x3ee8716cu, 0x3ee8716cu, 0x3ee8716cu}},
        {"vrot.q C000, S001, angle 0.3 == imm 4", 0xf3a4a080u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x3f419e34u, 0x3ee8716cu, 0x00000000u, 0x00000000u}},
        {"vrot.q C000, S001, angle 0.3 == imm 5", 0xf3a5a080u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x3ee8716cu, 0x3f419e34u, 0x3ee8716cu, 0x3ee8716cu}},
        {"vrot.q C000, S001, angle 0.3 == imm 10", 0xf3aaa080u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x3ee8716cu, 0x3ee8716cu, 0x3f419e34u, 0x3ee8716cu}},
        {"vrot.q C000, S001, angle 0.3 == imm 18", 0xf3b2a080u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0xbee8716cu, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vrot.q C000, S001, angle 0.3 == imm 23", 0xf3b7a080u, 0x000e4u, 0x000e4u, 0x000u, 12, PR_BOTH,
         {0x00000000u, 0xbee8716cu, 0x00000000u, 0x3f419e34u}},
        {"vrot.q C000, S002, angle 0.3 == imm 0", 0xf3a0c080u, 0x000e4u, 0x000e4u, 0x000u, 13, PR_BOTH,
         {0x3f419e34u, 0x3ee8716cu, 0x3ee8716cu, 0x3ee8716cu}},
        {"vrot.q C000, S002, angle 0.3 == imm 4", 0xf3a4c080u, 0x000e4u, 0x000e4u, 0x000u, 13, PR_BOTH,
         {0x3f800000u, 0x3ee8716cu, 0x00000000u, 0x00000000u}},
        {"vrot.q C000, S002, angle 0.3 == imm 5", 0xf3a5c080u, 0x000e4u, 0x000e4u, 0x000u, 13, PR_BOTH,
         {0x3ee8716cu, 0x3f419e34u, 0x3ee8716cu, 0x3ee8716cu}},
        {"vrot.q C000, S002, angle 0.3 == imm 10", 0xf3aac080u, 0x000e4u, 0x000e4u, 0x000u, 13, PR_BOTH,
         {0x3ee8716cu, 0x3ee8716cu, 0x3f419e34u, 0x3ee8716cu}},
        {"vrot.q C000, S002, angle 0.3 == imm 18", 0xf3b2c080u, 0x000e4u, 0x000e4u, 0x000u, 13, PR_BOTH,
         {0xbee8716cu, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vrot.q C000, S002, angle 0.3 == imm 23", 0xf3b7c080u, 0x000e4u, 0x000e4u, 0x000u, 13, PR_BOTH,
         {0x00000000u, 0xbee8716cu, 0x00000000u, 0x3f800000u}},
        {"vrot.q C000, S003, angle 0.3 == imm 0", 0xf3a0e080u, 0x000e4u, 0x000e4u, 0x000u, 14, PR_BOTH,
         {0x3f419e34u, 0x3ee8716cu, 0x3ee8716cu, 0x3ee8716cu}},
        {"vrot.q C000, S003, angle 0.3 == imm 4", 0xf3a4e080u, 0x000e4u, 0x000e4u, 0x000u, 14, PR_BOTH,
         {0x3f800000u, 0x3ee8716cu, 0x00000000u, 0x00000000u}},
        {"vrot.q C000, S003, angle 0.3 == imm 5", 0xf3a5e080u, 0x000e4u, 0x000e4u, 0x000u, 14, PR_BOTH,
         {0x3ee8716cu, 0x3f419e34u, 0x3ee8716cu, 0x3ee8716cu}},
        {"vrot.q C000, S003, angle 0.3 == imm 10", 0xf3aae080u, 0x000e4u, 0x000e4u, 0x000u, 14, PR_BOTH,
         {0x3ee8716cu, 0x3ee8716cu, 0x3f419e34u, 0x3ee8716cu}},
        {"vrot.q C000, S003, angle 0.3 == imm 18", 0xf3b2e080u, 0x000e4u, 0x000e4u, 0x000u, 14, PR_BOTH,
         {0xbee8716cu, 0x00000000u, 0x3f800000u, 0x00000000u}},
        {"vrot.q C000, S003, angle 0.3 == imm 23", 0xf3b7e080u, 0x000e4u, 0x000e4u, 0x000u, 14, PR_BOTH,
         {0x00000000u, 0xbee8716cu, 0x00000000u, 0x3f800000u}},
        /* overlap_vcrsp.expected */
        {"vcrsp.t C000, C000, C100", 0xf2848000u, 0x000e4u, 0x000e4u, 0x000u, 15, PR_BOTH,
         {0xc97e1450u, 0xc61f6c00u, 0xc2c80000u, 0x40800000u}},
        /* named vcrsp.t there, but bit 15 of its word is clear: a cross product of size .s */
        {"vcrsp.s S000, S100, S000", 0xf2800400u, 0x000e4u, 0x000e4u, 0x000u, 15, PR_STOP,
         {0x00000000u, 0x40000000u, 0x40400000u, 0x40800000u}},
        {"vcrsp.t C001, C000, C100", 0xf2848040u, 0x000e4u, 0x000e4u, 0x000u, 15, PR_BOTH,
         {0x3f800000u, 0xc69dc400u, 0x43480000u, 0xc2c80000u}},
        {"vcrsp.t C000, C001, C100", 0xf284c000u, 0x000e4u, 0x000e4u, 0x000u, 15, PR_BOTH,
         {0xc625b400u, 0x43460000u, 0xc2c60000u, 0x40800000u}},
        /* fcr31.expected */
        {"vmul denorm", 0x64058480u, 0x000e4u, 0x000e4u, 0x000u, 16, PR_BOTH,
         {0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u}},
    };
    int bad = 0;
    for (size_t k = 0; k < sizeof(rows) / sizeof(rows[0]); k++) {
        static const int reg[4] = {0x00, 0x04, 0x05, 0x08};
        const PrefixRow *row = &rows[k];
        CpuState before, aot, interp;
        uint8_t lane[4];
        int c = -1;
        setup_identity_compute(&before);
        for (int v = 0; v < 4; v++) {
            vreg_idx(reg[v], 4, lane);
            for (int i = 0; i < 4; i++) before.vi[lane[i]] = in[row->in][v][i];
        }
        for (int v = 0; v < 2 && row->in == 0; v++) {
            vreg_idx(0x06 + v, 4, lane);
            for (int i = 0; i < 4; i++) before.vi[lane[i]] = m100_rest[v][i];
        }
        before.vfpuCtrl[0] = row->sp;
        before.vfpuCtrl[1] = row->tp;
        before.vfpuCtrl[2] = row->dp;
        aot = interp = before;
        for (int i = 0; i < OVERLAP_DIFF_NCASES && row->how == PR_BOTH && c < 0; i++)
            if (overlap_diff_cases[i].w == row->w) c = i;
        const int kind = sr_vfpu_interp(&interp, row->w);
        int ok;
        if (row->how == PR_STOP) {
            ok = kind == SR_VFPU_OTHER && memcmp(&interp, &before, sizeof(before)) == 0;
        } else {
            vreg_idx(0x00, 4, lane);
            ok = kind == SR_VFPU_COMPUTE || kind == SR_VFPU_STATE;
            for (int i = 0; i < 4; i++) ok &= interp.vi[lane[i]] == row->want[i];
            ok &= interp.vfpuCtrl[0] == 0xe4u && interp.vfpuCtrl[1] == 0xe4u && interp.vfpuCtrl[2] == 0u;
            if (row->how == PR_BOTH) {
                if (c >= 0) overlap_diff_run_codegen(&aot, c);
                aot.pc = interp.pc;     /* a generated body names its address before it calls the interpreter */
                ok &= c >= 0 && memcmp(&aot, &interp, sizeof(aot)) == 0;
            }
        }
        g_checks++;
        if (ok) continue;
        g_failures++;
        bad = 1;
        vreg_idx(0x00, 4, lane);
        fprintf(stderr, "FAIL: pspautotests %s word 0x%08x kind=%d psp=%08x,%08x,%08x,%08x interp=%08x,%08x,%08x,%08x "
                "aot=%08x,%08x,%08x,%08x\n", row->label, row->w, kind, row->want[0], row->want[1], row->want[2],
                row->want[3], interp.vi[lane[0]], interp.vi[lane[1]], interp.vi[lane[2]], interp.vi[lane[3]],
                aot.vi[lane[0]], aot.vi[lane[1]], aot.vi[lane[2]], aot.vi[lane[3]]);
    }
    bad |= check_prefixes_extended_by_rule();
    bad |= check_lane_past_width_is_zero();
    bad |= check_prefix_constants_a_form_selects();
    bad |= check_transform_lane_past_width();
    return bad;
}

/* PSP-VFPU-PREFIX-002, -003 and -004 (PSP-3000, 2026-12-27 to 29, probe cases vfpu-prefix-forms, vfpu-prefix-widths
 * and vfpu-prefix-rest, issues #326 and #5706): 69, 64 and 52 forms, each
 * without a prefix over three operand sets (row n) and under eight vpfxs, eight vpfxt and eight vpfxd or combined
 * words over two of them (rows s0 to d1). A digest is the FNV-1a hash of one recorded row: for each cell a word of
 * flags (another register changed, VFPU_CC changed, a prefix is left; against the same set without a prefix: the
 * matrix's other columns, the random unit), then the destination's four words. stop_s and stop_d are the cells
 * that both lanes refuse, left out of the digest: their swizzle leaves the width of an unpack or a pair pack, and the
 * PSP then gives an earlier word of its prefix unit.
 * -004 besides: a vcmp cell runs all 16 conditions and records VFPU_CC after each (the second flag is then a bit above
 * the six), and row m holds the whole matrix of a form that writes it over an operand, without a prefix and with S
 * negated. */
enum { PLAIN, SEED, MATRIX, CC };               /* what a cell records: four lanes, the random unit, a matrix's last column */
struct prefix_form {
    const char *name;
    uint32_t w;
    uint8_t operands, result, stop_s, stop_d;
    uint32_t digest[8];
};

static uint32_t prefix_forms_hash(uint32_t h, uint32_t w) {
    for (int b = 0; b < 4; b++) h = (h ^ ((w >> (8 * b)) & 0xffu)) * 0x01000193u;
    return h;
}

static void prefix_form_state(CpuState *s, const uint32_t *operands, unsigned count) {
    static const uint32_t rcx[8] = {
        0x2468ace0u, 0x13579bdfu, 0x907f6e50u, 0xc4d5e6d8u, 0x3f800001u, 0x55555555u, 0x0f1e2d3cu, 0x7fc00000u,
    };
    setup_identity_compute(s);
    for (int i = 0; i < 128; i++) s->vi[i] = 0x3f800000u | ((uint32_t)i << 16);
    for (int i = 0; i < 4; i++) s->vi[32 + i] = 0x7a5a5a5au;
    memcpy(s->vi, operands, count * sizeof(*operands));
    s->vfpuCtrl[3] = 0x15u;
    for (int i = 0; i < 8; i++) s->vfpuCtrl[8 + i] = (rcx[i] & 0xfffffu) | 0x3f800000u;
}

/* One word through the interpreter (into *s) and the generated code: 1 when both ran, or both refused, and agree. */
static int prefix_form_lanes(CpuState *s, uint32_t w, int rest, int *rc) {
    CpuState aot = *s;
    *rc = sr_vfpu_interp(s, w);
    if (rest) residual_run(&aot, w); else prefix_form_run(&aot, w);
    aot.pc = s->pc;
    aot.r[7] = s->r[7];
    return sweep_stopped == (*rc == SR_VFPU_OTHER) && memcmp(&aot, s, sizeof(aot)) == 0;
}

/* PSP-VFPU-OVERLAP-001, case 309, boot 521. Each cell is the four words
 * at the column base and the probe's word-wise FNV over 128 registers,
 * S/T/D, CC and RCX0..7. Equal conditional move records share a table. */
static int check_vfpu_overlap_measured(void) {
    static const uint32_t ov_vrcp_p[][5] = {
        {0xbf000000u, 0x3eaaaaa8u, 0xc0a00000u, 0x40e00000u, 0x4dc7fc31u},
        {0xc1500000u, 0xbd9d89d8u, 0xc0a00000u, 0x40e00000u, 0x50744121u},
        {0xbf000000u, 0x3dba2e8cu, 0x41880000u, 0x41980000u, 0x99154545u},
    };
    static const uint32_t ov_vrcp_t[][5] = {
        {0xbf000000u, 0x3eaaaaa8u, 0xbe4cccccu, 0x40e00000u, 0x8727ccb5u},
        {0x3e124924u, 0x40dffffcu, 0x3e124924u, 0x40e00000u, 0x269570d5u},
        {0xc0000000u, 0xbf000000u, 0x3eaaaaa8u, 0xbe4cccccu, 0xbd5c278du},
        {0x41f80000u, 0x3d70f0f0u, 0x3d042108u, 0x40e00000u, 0xa2460451u},
        {0xbf000000u, 0x3dba2e8cu, 0xbd321640u, 0xc2140000u, 0xb5f7a5c5u},
    };
    static const uint32_t ov_vdiv_p[][5] = {
        {0x3f000000u, 0x3ec00000u, 0xc0a00000u, 0x40e00000u, 0x3fe049b9u},
        {0x3f000000u, 0x3ec00000u, 0xc1800000u, 0x42000000u, 0x2d2049b9u},
        {0x3ed00000u, 0xbfd00000u, 0xc0a00000u, 0x40e00000u, 0x70e049b9u},
        {0x3f000000u, 0x3fb00000u, 0x41880000u, 0x41980000u, 0xcc7049b9u},
        {0x40cfffffu, 0xbf1d89d9u, 0xc0a00000u, 0x40e00000u, 0x45f48ad1u},
        {0x40000000u, 0x3f3a2e8cu, 0x41880000u, 0x41980000u, 0x19954545u},
    };
    static const uint32_t ov_vdiv_t[][5] = {
        {0x3f000000u, 0x3ec00000u, 0x3ea00000u, 0x40e00000u, 0x75e049b9u},
        {0x3f000000u, 0x3ec00000u, 0x3ea00000u, 0x42000000u, 0x010049b9u},
        {0x3c600000u, 0xbd600000u, 0xbee00000u, 0x40e00000u, 0x402049b9u},
        {0xc0000000u, 0x3f000000u, 0x3ec00000u, 0x3ea00000u, 0x2f0049b9u},
        {0x3f924925u, 0xc05fffffu, 0xc0124925u, 0x40e00000u, 0xc023e404u},
        {0xc0000000u, 0x40000000u, 0x402aaaabu, 0x404ccccdu, 0x249207e1u},
        {0x3ef80000u, 0x40080000u, 0xbff80000u, 0x40e00000u, 0xb8c849b9u},
        {0x3f000000u, 0x3fb00000u, 0x3fb80000u, 0xc2140000u, 0xc99049b9u},
        {0x40f80000u, 0x3ef0f0f1u, 0xbf042108u, 0x40e00000u, 0xc645af52u},
        {0x40000000u, 0x3f3a2e8cu, 0x3f321643u, 0xc2140000u, 0xc7db87cau},
    };
    static const uint32_t ov_vhtfm2[][5] = {
        {0xc2440000u, 0xc2640000u, 0xc0a00000u, 0x40e00000u, 0xc4d849b9u},
        {0x41300000u, 0xc2640000u, 0xc1800000u, 0x42000000u, 0xc2ec49b9u},
        {0x41300000u, 0xc2640000u, 0x41880000u, 0x41980000u, 0x713c49b9u},
        {0xc2c80000u, 0x41d80000u, 0xc0a00000u, 0x40e00000u, 0xe8c049b9u},
    };
    static const uint32_t ov_vhtfm3[][5] = {
        {0xc42b4000u, 0xc3030000u, 0x43b18000u, 0x40e00000u, 0xa5d189b9u},
        {0xc3c30000u, 0xc3030000u, 0x43b18000u, 0x42000000u, 0xab43c9b9u},
        {0x41d80000u, 0x434f0000u, 0x43b18000u, 0x41980000u, 0xff06c9b9u},
        {0x41d80000u, 0xc3030000u, 0x43b18000u, 0xc2140000u, 0xe3d8c9b9u},
        {0x43a20000u, 0xc2de0000u, 0x43af8000u, 0x40e00000u, 0x33fbc9b9u},
        {0x42a00000u, 0x42960000u, 0xc3730000u, 0x41980000u, 0x69c749b9u},
    };
    static const uint32_t ov_vhtfm4[][5] = {
        {0x448d2000u, 0xc3c88000u, 0xc3510000u, 0x44764000u, 0x96fda9b9u},
        {0xc61c0800u, 0xc5662000u, 0xc3510000u, 0x44764000u, 0x4efa41b9u},
        {0x42ee0000u, 0x4582a800u, 0xc3510000u, 0x44764000u, 0x40cca1b9u},
        {0x42ee0000u, 0xc3c88000u, 0x444b4000u, 0x44764000u, 0x15f5c9b9u},
        {0x42ee0000u, 0xc3c88000u, 0xc3510000u, 0x44764000u, 0x408a89b9u},
        {0x44950000u, 0xc3d80000u, 0x44834000u, 0x43f30000u, 0x786709b9u},
        {0x43f80000u, 0x43bd0000u, 0xc4460000u, 0xc3de0000u, 0x95a749b9u},
    };
    static const uint32_t ov_vqmul_q[][5] = {
        {0xc38a0000u, 0xc0800000u, 0x43860000u, 0x44f48000u, 0x1e07c9b9u},
        {0xc36c0000u, 0x441b0000u, 0xc4b18000u, 0x44540000u, 0xe73ac9b9u},
        {0x47594400u, 0xc6d43800u, 0x44d68000u, 0xc4918000u, 0xd46b35b9u},
        {0x46f36800u, 0xc6673000u, 0xc61b7000u, 0x44750000u, 0x82d461b9u},
    };
    static const uint32_t ov_pfx_vsub_s[][5] = {
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x40c00000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x03c0e2efu},
        {0x40c00000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x03c0e2efu},
        {0x40900000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xcb70e2efu},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x40000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xea80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0xc0c00000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x83c0e2efu},
        {0xc0c00000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x83c0e2efu},
        {0xc0200000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd020e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
    };
    static const uint32_t ov_pfx_vsub_t[][5] = {
        {0x00000000u, 0xc0a00000u, 0x41300000u, 0x7a5a5a7du, 0xea424a1au},
        {0x00000000u, 0xc0a00000u, 0x41300000u, 0x7a5a5a7du, 0xea424a1au},
        {0x40c00000u, 0xc0a00000u, 0x41300000u, 0x7a5a5a7du, 0x7c824a1au},
        {0x40c00000u, 0xc0a00000u, 0x41300000u, 0x7a5a5a7du, 0x7c824a1au},
        {0x40900000u, 0xc0a00000u, 0x41300000u, 0x7a5a5a7du, 0x00124a1au},
        {0x3f800000u, 0x00000000u, 0x3f800000u, 0x7a5a5a7du, 0xd7524a1au},
        {0x3f800000u, 0xbf800000u, 0x3f800000u, 0x7a5a5a7du, 0x5ed24a1au},
        {0x7a5a5a7au, 0xc0a00000u, 0x41300000u, 0x7a5a5a7du, 0x17bc9688u},
        {0x40000000u, 0xc0a00000u, 0x41300000u, 0x7a5a5a7du, 0x2a424a1au},
        {0x40e00000u, 0xc1200000u, 0x41300000u, 0x7a5a5a7du, 0x41224a1au},
        {0x00000000u, 0xc0a00000u, 0x41300000u, 0x7a5a5a7du, 0xea424a1au},
        {0x00000000u, 0xc0a00000u, 0x41300000u, 0x7a5a5a7du, 0xea424a1au},
        {0xc0c00000u, 0xc0a00000u, 0x41300000u, 0x7a5a5a7du, 0xfc824a1au},
        {0xc0c00000u, 0xc0a00000u, 0x41300000u, 0x7a5a5a7du, 0xfc824a1au},
        {0xc0200000u, 0xc0a00000u, 0x41300000u, 0x7a5a5a7du, 0xfc624a1au},
        {0xc1200000u, 0x40e00000u, 0x41300000u, 0x7a5a5a7du, 0x9a224a1au},
    };
    static const uint32_t ov_pfx_vmul_s[][5] = {
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0xc1000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3380e2efu},
        {0xc1000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3380e2efu},
        {0xc0000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x6a80e2efu},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x41000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xb380e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0xc1000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3380e2efu},
        {0xc1000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3380e2efu},
        {0xbf800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5900e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
    };
    static const uint32_t ov_pfx_vmul_p[][5] = {
        {0x00000000u, 0x41c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x4006be56u},
        {0x00000000u, 0x41c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x4006be56u},
        {0xc1000000u, 0x41c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x7706be56u},
        {0xc1000000u, 0x41c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x7706be56u},
        {0xc0000000u, 0x41c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x0006be56u},
        {0x3f800000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3d46be56u},
        {0x3f800000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3d46be56u},
        {0x7a5a5a7au, 0x41c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd06d2a04u},
        {0x41000000u, 0x41c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xf706be56u},
        {0xc1400000u, 0xc1800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x2806be56u},
        {0x00000000u, 0x41c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x4006be56u},
        {0x00000000u, 0x41c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x4006be56u},
        {0xc1000000u, 0x41c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x7706be56u},
        {0xc1000000u, 0x41c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x7706be56u},
        {0xbf800000u, 0x41c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x6986be56u},
        {0xc1800000u, 0xc1400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x4e06be56u},
    };
    static const uint32_t ov_pfx_vdiv_p[][5] = {
        {0x3f000000u, 0x00000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xb946be56u},
        {0x3f000000u, 0x00000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xb946be56u},
        {0x3f000000u, 0xbec00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x1806be56u},
        {0x3f000000u, 0x3ec00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x9806be56u},
        {0x3f000000u, 0x3d800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5ec6be56u},
        {0x3f000000u, 0x3ec00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x9806be56u},
        {0x3f000000u, 0x3ec00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x9806be56u},
        {0x3f000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5d80e2efu},
        {0x3f000000u, 0x3ec00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x9806be56u},
        {0x3f000000u, 0x00000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xb946be56u},
        {0x3f000000u, 0x00000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xb946be56u},
        {0x3f000000u, 0x00000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xb946be56u},
        {0x3f000000u, 0xbec00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x1806be56u},
        {0x3f000000u, 0x3ec00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x9806be56u},
        {0x3f000000u, 0x40c00000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x1206be56u},
        {0x3f000000u, 0x00000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xb946be56u},
    };
    static const uint32_t ov_pfx_vmov_s[][5] = {
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x40000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xea80e2efu},
        {0x40000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xea80e2efu},
        {0x3f000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5d80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0xbf800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5900e2efu},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0xc0000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x6a80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
    };
    static const uint32_t ov_pfx_vsat0_s[][5] = {
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x3f000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5d80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
    };
    static const uint32_t ov_pfx_vsat0_p[][5] = {
        {0x00000000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xabc6be56u},
        {0x00000000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xabc6be56u},
        {0x3f800000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3d46be56u},
        {0x3f800000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3d46be56u},
        {0x3f000000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xc8c6be56u},
        {0x00000000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xabc6be56u},
        {0x00000000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xabc6be56u},
        {0x7a5a5a7au, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xfe2d2a04u},
        {0x00000000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xabc6be56u},
        {0x3f800000u, 0x00000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x44c6be56u},
    };
    static const uint32_t ov_pfx_vsat1_s[][5] = {
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x3f000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5d80e2efu},
        {0xbf800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5900e2efu},
        {0xbf800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5900e2efu},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0xbf800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5900e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
    };
    static const uint32_t ov_pfx_vmin_s[][5] = {
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0xc0800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x1a00e2efu},
        {0xc0800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x1a00e2efu},
        {0xc0800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x1a00e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0xbf800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5900e2efu},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0xc0800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x1a00e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0xc0000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x6a80e2efu},
        {0xc0000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x6a80e2efu},
        {0xc0000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x6a80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
    };
    static const uint32_t ov_pfx_vmax_p[][5] = {
        {0x00000000u, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xef46be56u},
        {0x00000000u, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xef46be56u},
        {0x40000000u, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x2f46be56u},
        {0x40000000u, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x2f46be56u},
        {0x3f000000u, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xc446be56u},
        {0x00000000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xabc6be56u},
        {0xbf800000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xbd46be56u},
        {0x7a5a5a7au, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x91ad2a04u},
        {0xc0000000u, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaf46be56u},
        {0x40400000u, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd286be56u},
        {0x00000000u, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xef46be56u},
        {0x00000000u, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xef46be56u},
        {0x40800000u, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x18c6be56u},
        {0x40800000u, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x18c6be56u},
        {0x3f000000u, 0x41000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xc446be56u},
        {0x41000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x6186be56u},
    };
    static const uint32_t ov_pfx_vslt_s[][5] = {
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
    };
    static const uint32_t ov_pfx_vscmp_p[][5] = {
        {0x00000000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x2bc6be56u},
        {0x00000000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x2bc6be56u},
        {0x3f800000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xbd46be56u},
        {0x3f800000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xbd46be56u},
        {0x3f800000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xbd46be56u},
        {0x3f800000u, 0x00000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x44c6be56u},
        {0x3f800000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xbd46be56u},
        {0x7a5a5a7au, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x7e2d2a04u},
        {0x3f800000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xbd46be56u},
        {0x3f800000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xbd46be56u},
        {0x00000000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x2bc6be56u},
        {0x00000000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x2bc6be56u},
        {0xbf800000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3d46be56u},
        {0xbf800000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3d46be56u},
        {0xbf800000u, 0xbf800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3d46be56u},
        {0xbf800000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xbd46be56u},
    };
    static const uint32_t ov_pfx_vscl_s[][5] = {
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x2980e2efu},
    };
    static const uint32_t ov_pfx_vscl_t[][5] = {
        {0x00000000u, 0xc1400000u, 0x41a00000u, 0x7a5a5a7du, 0xb3f24a1au},
        {0x00000000u, 0x7f800000u, 0xff800000u, 0x7a5a5a7du, 0xcf524a1au},
    };
    static const uint32_t ov_pfx_vmscl_p[][5] = {
        {0x00000000u, 0x42500000u, 0x7a5a5a80u, 0x7a5a5a81u, 0x2776b689u},
        {0x00000000u, 0xff800000u, 0x7a5a5a80u, 0x7a5a5a81u, 0x1a46b689u},
    };
    static const uint32_t ov_s_yes[][5] = {
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x40000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xea80e2efu},
        {0x40000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xea80e2efu},
        {0x3f000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5d80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0xbf800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5900e2efu},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0xc0000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x6a80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0xc0000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x6a80e2efu},
        {0xc0000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x6a80e2efu},
        {0xc0000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x6a80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
    };
    static const uint32_t ov_p_yes[][5] = {
        {0x00000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x8086be56u},
        {0x00000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x8086be56u},
        {0x40000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xc086be56u},
        {0x40000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xc086be56u},
        {0x3f000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x2786be56u},
        {0x00000000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xabc6be56u},
        {0xbf800000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xbd46be56u},
        {0x7a5a5a7au, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x64ed2a04u},
        {0xc0000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x4086be56u},
        {0x40400000u, 0xc0000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x7786be56u},
        {0x00000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x8086be56u},
        {0x00000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x8086be56u},
        {0xc0000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x4086be56u},
        {0xc0000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x4086be56u},
        {0xc0000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x4086be56u},
        {0xc0000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x4086be56u},
    };
    static const uint32_t ov_s_no[][5] = {
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x3f800000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd900e2efu},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0xfa5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x586049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x3f000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5d80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
    };
    static const uint32_t ov_p_mix[][5] = {
        {0x00000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x8086be56u},
        {0x00000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x8086be56u},
        {0x7a5a5a7au, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x64ed2a04u},
        {0x7a5a5a7au, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x64ed2a04u},
        {0x7a5a5a7au, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x64ed2a04u},
        {0x3f800000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3d46be56u},
        {0x3f800000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3d46be56u},
        {0x7a5a5a7au, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x64ed2a04u},
        {0x7a5a5a7au, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x64ed2a04u},
        {0x7a5a5a7au, 0xc0000000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x90ad2a04u},
        {0x00000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x8086be56u},
        {0x00000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x8086be56u},
        {0xfa5a5a7au, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xe4ed2a04u},
        {0x7a5a5a7au, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x64ed2a04u},
        {0x3f000000u, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x2786be56u},
        {0x7a5a5a7bu, 0x40400000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0xf7a0b4c5u},
    };
    static const uint32_t ov_p_no[][5] = {
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x3f800000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3d46be56u},
        {0x3f800000u, 0x3f800000u, 0x7a5a5a7cu, 0x7a5a5a7du, 0x3d46be56u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0xfa5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x586049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x3f000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5d80e2efu},
        {0x7a5a5a7bu, 0x7a5a5a7au, 0x7a5a5a7cu, 0x7a5a5a7du, 0x9b8c4423u},
    };
    static const uint32_t ov_t_yes[][5] = {
        {0x00000000u, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0x19f24a1au},
        {0x00000000u, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0x19f24a1au},
        {0x40000000u, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0x59f24a1au},
        {0x40000000u, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0x59f24a1au},
        {0x3f000000u, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0x48f24a1au},
        {0x00000000u, 0x3f800000u, 0x00000000u, 0x7a5a5a7du, 0x6ad24a1au},
        {0xbf800000u, 0x3f800000u, 0xbf800000u, 0x7a5a5a7du, 0xded24a1au},
        {0x7a5a5a7au, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0x7bec9688u},
        {0xc0000000u, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0xd9f24a1au},
        {0x40400000u, 0xc0000000u, 0xc0a00000u, 0x7a5a5a7du, 0x78f24a1au},
        {0x00000000u, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0x19f24a1au},
        {0x00000000u, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0x19f24a1au},
        {0xc0000000u, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0xd9f24a1au},
        {0xc0000000u, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0xd9f24a1au},
        {0xc0000000u, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0xd9f24a1au},
        {0xc0000000u, 0x40400000u, 0xc0a00000u, 0x7a5a5a7du, 0xd9f24a1au},
    };
    static const uint32_t ov_t_no[][5] = {
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x7a5a5a7du, 0xded24a1au},
        {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x7a5a5a7du, 0xded24a1au},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0x00000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xaa80e2efu},
        {0xfa5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x586049b9u},
        {0x7a5a5a7au, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0xd86049b9u},
        {0x3f000000u, 0x7a5a5a7bu, 0x7a5a5a7cu, 0x7a5a5a7du, 0x5d80e2efu},
        {0x7a5a5a7bu, 0x7a5a5a7au, 0x7a5a5a7cu, 0x7a5a5a7du, 0x9b8c4423u},
    };
    static const struct {
        const char *name;
        uint32_t words[10];
        unsigned count;
        const uint32_t (*expected)[5];
    } rows[] = {
        {"vrcp-p", {0xd0100080u, 0xd0102180u, 0xd0102081u}, 3, ov_vrcp_p},
        {"vrcp-t", {0xd0108000u, 0xd010c000u, 0xd0108040u, 0xd010a200u, 0xd010a002u}, 5, ov_vrcp_t},
        {"vdiv-p", {0x63840080u, 0x63840084u, 0x63842180u, 0x63842081u, 0x63a10480u, 0x63a00481u}, 6, ov_vdiv_p},
        {"vdiv-t", {0x63848000u, 0x63848004u, 0x6384c000u, 0x63848040u, 0x63c08400u, 0x63808440u, 0x6384a200u, 0x6384a002u, 0x63a28400u, 0x63a08402u}, 10, ov_vdiv_t},
        {"vhtfm2", {0xf0840000u, 0xf0840004u, 0xf0840001u, 0xf0a10400u}, 4, ov_vhtfm2},
        {"vhtfm3", {0xf1040080u, 0xf1040084u, 0xf1040081u, 0xf1040082u, 0xf1210480u, 0xf1200481u}, 6, ov_vhtfm3},
        {"vhtfm4", {0xf1848000u, 0xf1848004u, 0xf1848001u, 0xf1848002u, 0xf1848003u, 0xf1a18400u, 0xf1a08401u}, 7, ov_vhtfm4},
        {"vqmul-q", {0xf2a18480u, 0xf2a08481u, 0xf2a28480u, 0xf2a38480u}, 4, ov_vqmul_q},
        {"pfx-vsub-s", {0x60840008u}, 16, ov_pfx_vsub_s},
        {"pfx-vsub-t", {0x60848008u}, 16, ov_pfx_vsub_t},
        {"pfx-vmul-s", {0x64040008u}, 16, ov_pfx_vmul_s},
        {"pfx-vmul-p", {0x64040088u}, 16, ov_pfx_vmul_p},
        {"pfx-vdiv-p", {0x63840088u}, 16, ov_pfx_vdiv_p},
        {"pfx-vmov-s", {0xd0000008u}, 10, ov_pfx_vmov_s},
        {"pfx-vsat0-s", {0xd0040008u}, 10, ov_pfx_vsat0_s},
        {"pfx-vsat0-p", {0xd0040088u}, 10, ov_pfx_vsat0_p},
        {"pfx-vsat1-s", {0xd0050008u}, 10, ov_pfx_vsat1_s},
        {"pfx-vmin-s", {0x6d040008u}, 16, ov_pfx_vmin_s},
        {"pfx-vmax-p", {0x6d840088u}, 16, ov_pfx_vmax_p},
        {"pfx-vslt-s", {0x6f840008u}, 16, ov_pfx_vslt_s},
        {"pfx-vscmp-p", {0x6e840088u}, 16, ov_pfx_vscmp_p},
        {"pfx-vscl-s", {0x65040008u}, 2, ov_pfx_vscl_s},
        {"pfx-vscl-t", {0x65048008u}, 2, ov_pfx_vscl_t},
        {"pfx-vmscl-p", {0xf2040088u}, 2, ov_pfx_vmscl_p},
        {"pfx-vcmovf-s-1", {0xd2a90008u}, 16, ov_s_yes},
        {"pfx-vcmovf-p-1", {0xd2a90088u}, 16, ov_p_yes},
        {"pfx-vcmovf-s-6", {0xd2ae0008u}, 16, ov_s_no},
        {"pfx-vcmovf-p-6", {0xd2ae0088u}, 16, ov_p_mix},
        {"pfx-vcmovt-s-2", {0xd2a20008u}, 16, ov_s_yes},
        {"pfx-vcmovt-s-3", {0xd2a30008u}, 16, ov_s_no},
        {"pfx-vcmovt-s-4", {0xd2a40008u}, 16, ov_s_yes},
        {"pfx-vcmovt-s-5", {0xd2a50008u}, 16, ov_s_no},
        {"pfx-vcmovf-s-2", {0xd2aa0008u}, 16, ov_s_no},
        {"pfx-vcmovf-s-3", {0xd2ab0008u}, 16, ov_s_yes},
        {"pfx-vcmovf-s-4", {0xd2ac0008u}, 16, ov_s_no},
        {"pfx-vcmovf-s-5", {0xd2ad0008u}, 16, ov_s_yes},
        {"pfx-vcmovt-p-2", {0xd2a20088u}, 16, ov_p_yes},
        {"pfx-vcmovt-p-3", {0xd2a30088u}, 16, ov_p_no},
        {"pfx-vcmovt-p-4", {0xd2a40088u}, 16, ov_p_yes},
        {"pfx-vcmovt-p-5", {0xd2a50088u}, 16, ov_p_no},
        {"pfx-vcmovf-p-2", {0xd2aa0088u}, 16, ov_p_no},
        {"pfx-vcmovf-p-3", {0xd2ab0088u}, 16, ov_p_yes},
        {"pfx-vcmovf-p-4", {0xd2ac0088u}, 16, ov_p_no},
        {"pfx-vcmovf-p-5", {0xd2ad0088u}, 16, ov_p_yes},
        {"pfx-vcmovt-t-2", {0xd2a28008u}, 16, ov_t_yes},
        {"pfx-vcmovt-t-3", {0xd2a38008u}, 16, ov_t_no},
        {"pfx-vcmovt-t-4", {0xd2a48008u}, 16, ov_t_yes},
        {"pfx-vcmovt-t-5", {0xd2a58008u}, 16, ov_t_no},
        {"pfx-vcmovf-t-2", {0xd2aa8008u}, 16, ov_t_no},
        {"pfx-vcmovf-t-3", {0xd2ab8008u}, 16, ov_t_yes},
        {"pfx-vcmovf-t-4", {0xd2ac8008u}, 16, ov_t_no},
        {"pfx-vcmovf-t-5", {0xd2ad8008u}, 16, ov_t_yes},
    };
    static const float inputs[] = {
        -2, 3, -5, 7, 11, -13, 17, 19, -23, 29, 31, -37, 41, 43, -47, 53,
        -4, 8, -16, 32, 6, 9, -12, 15, 18, -21, 24, 27, -30, 33, 36, -39,
    };
    static const uint32_t prefix[][3] = {
        {0xe4, 0xe4, 0},
        {0xe7, 0xe4, 0}, {0x100e7, 0xe4, 0}, {0x100e4, 0xe4, 0}, {0x1e4, 0xe4, 0}, {0x10e7, 0xe4, 0},
        {0xe4, 0xe4, 0x55}, {0xe4, 0xe4, 0xff}, {0xe4, 0xe4, 0x100}, {0xe4, 0xe4, 0x800}, {0xe1, 0xe4, 0},
        {0xe4, 0xe7, 0}, {0xe4, 0x100e7, 0}, {0xe4, 0x100e4, 0}, {0xe4, 0x1e4, 0}, {0xe4, 0x10e7, 0},
        {0xe4, 0xe1, 0},
    };
    int bad = 0;
    for (unsigned r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
        const int prefixed = !rows[r].words[1];
        for (unsigned c = 0; c < rows[r].count; c++) {
            const uint32_t w = rows[r].words[prefixed ? 0 : c];
            CpuState s;
            uint32_t image[128];
            for (unsigned i = 0; i < 128; i++) image[i] = 0x7a5a5a5au + i;
            memcpy(image, inputs, sizeof(inputs));
            if (rows[r].count == 2 && c == 1) image[16] = 0x7f800000u;
            prefix_form_state(&s, image, 128);
            memcpy(s.vfpuCtrl, prefix[prefixed ? c + 1 : 0], sizeof(prefix[0]));
            int rc;
            int agree = prefix_form_lanes(&s, w, 1, &rc);
            CHECKB(bad, agree && rc != SR_VFPU_OTHER, "case 309 generated body and interpreter both execute and agree");
            const unsigned at = (w & 31u) * 4u + (w == 0xf2040088u ? 4u : 0u);
            uint32_t got[5];
            memcpy(got, s.vi + at, 16);
            uint32_t hash = 2166136261u;
            for (unsigned i = 0; i < 128; i++) hash = (hash ^ s.vi[i]) * 16777619u;
            for (unsigned i = 0; i < 12; i++) hash = (hash ^ s.vfpuCtrl[i < 4 ? i : i + 4]) * 16777619u;
            got[4] = hash;
            for (unsigned i = 0; i < 5; i++) {
                uint32_t want = rows[r].expected[c][i];
                if (!agree || got[i] != want)
                    fprintf(stderr, "%s %08x out%u: %08x want %08x\n", rows[r].name, w, 5*c+i, got[i], want);
                CHECKB(bad, got[i] == want, "case 309 measured destination and register checksum");
            }
        }
    }
    return bad;
}

static int check_prefix_form_rows(const struct prefix_form *forms, size_t count, int rest) {
    static const uint32_t source[8] = {0xf00e4u, 0x00fe4u, 0x000b1u, 0x0001bu, 0x00000u, 0x0f0e4u, 0x0ffe4u, 0x440d0u};
    static const uint32_t dest[2][8][3] = {
        {{0xe4u, 0xe4u, 0x055u}, {0xe4u, 0xe4u, 0x0ffu}, {0xe4u, 0xe4u, 0xa00u}, {0xe4u, 0xe4u, 0x500u},
         {0xe4u, 0xe4u, 0x231u}, {0xf00e4u, 0xf00e4u, 0u}, {0x00fe4u, 0x0f0e4u, 0u}, {0x0001bu, 0x000b1u, 0x0ffu}},
        {{0xe4u, 0xe4u, 0x055u}, {0xe4u, 0xe4u, 0x0ffu}, {0xe4u, 0xe4u, 0xa00u}, {0xe4u, 0xe4u, 0x500u},
         {0x0f0e4u, 0x0f0b1u, 0u}, {0x0001bu, 0x0001bu, 0u}, {0xf001bu, 0xe4u, 0u}, {0xe4u, 0xf001bu, 0u}},
    };
    static const uint32_t sets[3][3][8] = {             /* C000, then C010 */
        {{0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u, 0xbfc00000u, 0x40200000u},
         {0xffc00022u, 0x7f800000u, 0x00000001u, 0x80000000u, 0x3f800000u, 0xff800000u, 0x80000001u, 0x00000000u},
         {0x00000000u, 0x7f800033u, 0x807fffffu, 0xbf800000u, 0x80000000u, 0x40000000u, 0x7f800000u, 0x7fc00011u}},
        {{0x00000001u, 0x80000001u, 0x00000000u, 0x007fffffu, 0x00000000u, 0x00000000u, 0x00000001u, 0x00800000u},
         {0x807fffffu, 0x00800000u, 0x80000000u, 0x3fc00000u, 0x80000000u, 0x007fffffu, 0x80000001u, 0x3fc00000u},
         {0x7fc00000u, 0x00000001u, 0xff800000u, 0x80800000u, 0x00000001u, 0x7fc00000u, 0x80000001u, 0x807fffffu}},
        {{0x82404120u, 0x7f80ff01u, 0x01020304u, 0x60dcba98u, 0x3c00c000u, 0x7bff0400u, 0x41204280u, 0xc120c0a0u},
         {0x41208480u, 0xc0a0c0a0u, 0x42c83e00u, 0x7c01fe00u, 0x80402010u, 0x00ff00ffu, 0x7fffffffu, 0x80000000u},
         {0x00000000u, 0xffffffffu, 0x3f800000u, 0xbf800000u, 0x00000001u, 0x00018000u, 0x7fff8000u, 0x12345678u}},
    };
    static const uint8_t seed[4] = {8, 12, 11, 15};     /* RCX0, RCX4, RCX3, RCX7 */
    static const char *const rows[8] = {"n", "s0", "s1", "t0", "t1", "d0", "d1", "m"};
    int bad = 0;
    for (size_t f = 0; f < count; f++) {
        const uint32_t w = forms[f].w;
        const int result = forms[f].result;
        const unsigned at = result == SEED ? 32u : ((w >> 2) & 7u) * 16u + (w & 3u) * 4u;
        const unsigned end = at + (result == MATRIX ? 4u + ((w >> 5) & 4u) + ((w >> 12) & 8u) : 4u);
        for (int r = 0; r < 8; r++) {
            if (r == 7 && !forms[f].digest[r]) continue;
            uint32_t h = 0x811c9dc5u;
            int ok = 1;
            for (int c = 0; c < (r == 0 ? 3 : r == 7 ? 2 : 8); c++) {
                const int set = r == 0 ? c : r == 7 ? 0 : (r - 1) % 2;
                const int kind = r == 0 || r == 7 ? 3 : (r - 1) / 2;                    /* 0 s, 1 t, 2 d */
                CpuState before, plain, interp;
                prefix_form_state(&before, sets[forms[f].operands][set], 8);
                plain = before;
                const int done = sr_vfpu_interp(&plain, w);
                ok &= done == (result == SEED || result == CC ? SR_VFPU_STATE : SR_VFPU_COMPUTE);
                if (kind == 0 || (r == 7 && c == 1)) before.vfpuCtrl[0] = source[r == 7 ? 0 : c];
                if (kind == 1) before.vfpuCtrl[1] = source[c];
                if (kind == 2) memcpy(before.vfpuCtrl, dest[rest][c], sizeof(dest[rest][c]));
                uint32_t flags = 0, out[4] = {0, 0, 0, 0};
                int rc = done;
                for (uint32_t cond = 0; cond < (result == CC ? 16u : 1u); cond++) {
                    interp = before;
                    ok &= prefix_form_lanes(&interp, w | cond, rest, &rc);
                    if (((kind == 0 ? forms[f].stop_s : kind == 2 ? forms[f].stop_d : 0u) >> c) & 1u) break;
                    ok &= rc == done;
                    for (unsigned i = 0; i < 128u; i++) {
                        flags |= (uint32_t)((result == CC || i < at || i >= end) && interp.vi[i] != before.vi[i]);
                        flags |= (uint32_t)(result != CC && i >= at && i + 4u < end && interp.vi[i] != plain.vi[i]) << 3;
                    }
                    flags |= (uint32_t)(result == CC ? interp.vfpuCtrl[3] > 0x3fu : interp.vfpuCtrl[3] != 0x15u) << 1;
                    flags |= (uint32_t)(interp.vfpuCtrl[0] != 0xe4u || interp.vfpuCtrl[1] != 0xe4u ||
                                        interp.vfpuCtrl[2] != 0u) << 2;
                    flags |= (uint32_t)(memcmp(&interp.vfpuCtrl[8], &plain.vfpuCtrl[8], 8 * sizeof(uint32_t)) != 0) << 4;
                    if (result == CC) out[cond / 4u] |= (interp.vfpuCtrl[3] & 0xffu) << (8u * (cond % 4u));
                }
                if (rc == SR_VFPU_OTHER) {
                    ok &= memcmp(&interp, &before, sizeof(before)) == 0;
                    continue;
                }
                if (r == 7) {
                    for (int i = 0; i < 16; i++) h = prefix_forms_hash(h, interp.vi[i]);
                    continue;
                }
                h = prefix_forms_hash(h, flags);
                for (unsigned i = 0; i < 4u; i++)
                    h = prefix_forms_hash(h, result == CC ? out[i] : result == SEED ? interp.vfpuCtrl[seed[i]]
                                                                                    : interp.vi[end - 4u + i]);
            }
            g_checks++;
            if (ok && h == forms[f].digest[r]) continue;
            g_failures++;
            bad = 1;
            fprintf(stderr, "FAIL: PSP-VFPU-PREFIX-%s %s row %s: digest %08x, recorded %08x%s\n", rest ? "004" : "002/-003",
                    forms[f].name, rows[r], h, forms[f].digest[r], ok ? "" : "; a stop or the generated code is wrong");
        }
    }
    return bad;
}

static int check_vfpu_prefix_forms_measured(void) {
    static const struct prefix_form forms[] = {
        {"vsgn.q", 0xd04a8088u, 0, 0, 0x00, 0x00, {0x7a8e51e5u, 0x1de39cb8u, 0xa801e4b5u, 0x9f701f35u, 0x5c67c025u, 0xbaa02a65u, 0x8a79e438u}},
        {"vbfy1.p", 0xd0420088u, 0, 0, 0x00, 0x00, {0xf2fbc688u, 0x9c19c3bbu, 0x64243234u, 0x0de947c2u, 0xcf56d565u, 0xccd66ec5u, 0x86ea3288u}},
        {"vbfy1.q", 0xd0428088u, 0, 0, 0x00, 0x00, {0x2c5202f8u, 0xaf335963u, 0x43ca0713u, 0x0e05219eu, 0x3a9dc4e2u, 0x91cf73edu, 0x4e6e2ec5u}},
        {"vbfy2.q", 0xd0438088u, 0, 0, 0x00, 0x00, {0xbcb708cdu, 0x2bb7ec7au, 0x8b252f6cu, 0x4dc0355du, 0x99ef7159u, 0x8d1a34e2u, 0x51870f2cu}},
        {"vsrt1.q", 0xd0408088u, 0, 0, 0x00, 0x00, {0xa3520a6du, 0x56bf608bu, 0xe4e27bc0u, 0x03a45aedu, 0xe48cd7bbu, 0x0aacf15du, 0x101a63afu}},
        {"vsrt2.q", 0xd0418088u, 0, 0, 0x00, 0x00, {0x61065a64u, 0xf9aa0ca2u, 0x34cc671eu, 0xbdab51f0u, 0x9ccb998fu, 0x247cc8f5u, 0x35e90e74u}},
        {"vsrt3.q", 0xd0488088u, 0, 0, 0x00, 0x00, {0xae628f59u, 0xdde6be15u, 0x63eb5c6bu, 0x5daa7fcbu, 0x65da9dd4u, 0x8c7a14f5u, 0xac21a40au}},
        {"vsrt4.q", 0xd0498088u, 0, 0, 0x00, 0x00, {0x150e87b8u, 0x62c34140u, 0xa26c8169u, 0x90e2020fu, 0x69236cbdu, 0xe38bc405u, 0x1d73ad73u}},
        {"vfad.p", 0xd0460088u, 0, 0, 0x00, 0x00, {0xd147ca10u, 0x063d2e01u, 0x2f348294u, 0xd7f0270du, 0x69a3e345u, 0xb1bf25cdu, 0xfebf0829u}},
        {"vfad.t", 0xd0468008u, 0, 0, 0x00, 0x00, {0x14a87b35u, 0xd5933354u, 0x2f348294u, 0x9bd3601du, 0x69a3e345u, 0xf4155dddu, 0xfebf0829u}},
        {"vfad.q", 0xd0468088u, 0, 0, 0x00, 0x00, {0x639c798du, 0x6bb96ad8u, 0x2f348294u, 0x9bdd009du, 0x69a3e345u, 0x69bbd869u, 0xfebf0829u}},
        {"vavg.p", 0xd0470088u, 0, 0, 0x00, 0x00, {0xd0f1449bu, 0x7a4560ceu, 0x4a359e94u, 0xc7115845u, 0x69a3e345u, 0xedbf1208u, 0xfebf0829u}},
        {"vavg.t", 0xd0478008u, 0, 0, 0x00, 0x00, {0x4a64c990u, 0xca0fbcf2u, 0x323dbd01u, 0x4e66d1c5u, 0x69a3e345u, 0x66465015u, 0xfebf0829u}},
        {"vavg.q", 0xd0478088u, 0, 0, 0x00, 0x00, {0x37465988u, 0xfc7c2fb8u, 0x70d31394u, 0xbf1ba6b5u, 0x69a3e345u, 0x07804ec4u, 0xfebf0829u}},
        {"vocp.p", 0xd0440088u, 0, 0, 0x00, 0x00, {0x8c098a18u, 0xe84a4f3fu, 0x986fcf22u, 0xed9a68a5u, 0x9c1568c5u, 0x40653088u, 0xf8089785u}},
        {"vocp.q", 0xd0448088u, 0, 0, 0x00, 0x00, {0x0d42440bu, 0x95318a7fu, 0x97f5cdd1u, 0x60692a7eu, 0x8d8126b5u, 0xeed7d980u, 0x34dea7f4u}},
        {"vsocp.s", 0xd0450008u, 0, 0, 0x00, 0x00, {0x24eb24e5u, 0xd5264a15u, 0x57527755u, 0xaf08b5c5u, 0xd23e1945u, 0x1b66f64du, 0x5798a089u}},
        {"vsocp.p", 0xd0450088u, 0, 0, 0x00, 0x00, {0xad112d45u, 0x1336394bu, 0x2fee0bc2u, 0xa3862815u, 0x10511485u, 0x38bd2a28u, 0xa6a2c17cu}},
        {"vwbn.s", 0xd3800008u, 0, 0, 0x00, 0x00, {0xe2fccd16u, 0x1d014c05u, 0xc6db574du, 0x7d2a3fc5u, 0xb546bc75u, 0x793187c0u, 0xd531edf9u}},
        {"vrcp.q", 0xd0108088u, 0, 0, 0x00, 0x00, {0xa9505985u, 0x0d1da866u, 0xfd693852u, 0x644e8c55u, 0xb63b94c5u, 0x783e2899u, 0x461464d5u}},
        {"vnrcp.q", 0xd0188088u, 0, 0, 0x00, 0x00, {0x2df25d85u, 0x444f59e6u, 0xa2d742d2u, 0xe6218455u, 0x3ab014c5u, 0x1368d249u, 0x185f156du}},
        {"vrexp2.q", 0xd01c8088u, 0, 0, 0x00, 0x00, {0x45a0d780u, 0x7e9088c5u, 0x536a4685u, 0x5b2990b5u, 0x8833f4c5u, 0x08204739u, 0x2f814a2du}},
        {"vf2h.p", 0xd0320088u, 0, 0, 0x00, 0x00, {0x6494c486u, 0x4c714207u, 0x167223dbu, 0x014019c5u, 0xcede8a45u, 0x0ab1e292u, 0x7faddb6eu}},
        {"vf2h.q", 0xd0328088u, 0, 0, 0x00, 0x00, {0x23c0789fu, 0x1dfb1730u, 0x3455deebu, 0xe023cc85u, 0xea566ec5u, 0xe09f1c54u, 0x432c9d2fu}},
        {"vf2iz.q", 0xd2258088u, 0, 0, 0x00, 0x00, {0xbcf1403du, 0xe36c692eu, 0x0be06cb5u, 0xfcbb36a5u, 0x23b25005u, 0x7e231432u, 0x962febc5u}},
        {"vdet.p", 0x67010088u, 0, 0, 0x00, 0x00, {0x2ba64d23u, 0xe3a22e46u, 0xbd193748u, 0xa773e078u, 0x69a3e345u, 0xa8d5dad5u, 0x916f9ef5u}},
        {"vsbn.s", 0x61010008u, 0, 0, 0x00, 0x00, {0xaad36fbbu, 0x631b8428u, 0x562bc0a4u, 0xb1d3c165u, 0xb546bc75u, 0x0a3be2cdu, 0xd531edf9u}},
        {"vcrs.t", 0x66818008u, 0, 0, 0x00, 0x00, {0x053845c1u, 0x5423c8f5u, 0x964d52f6u, 0x55814b82u, 0x3d2ba8ddu, 0x34878a5du, 0xe25de584u}},
        {"vhdp.q", 0x66018088u, 0, 0, 0x00, 0x00, {0x52c2e9b0u, 0xa6f11ec1u, 0x83ac18edu, 0x855406edu, 0x69a3e345u, 0xac92165cu, 0xfebf0829u}},
        {"vscl.q", 0x65018088u, 0, 0, 0x00, 0x00, {0x314f06eau, 0xdf0ad002u, 0xa32ae716u, 0x46e4f363u, 0x215a38d4u, 0x02531bddu, 0x7f9f1838u}},
        {"vdiv.q", 0x63818088u, 0, 0, 0x00, 0x00, {0x0f80b22au, 0xddb8eed0u, 0x7ad90d44u, 0x12628ff5u, 0x01d7d479u, 0xb4cbce12u, 0xbbe04e75u}},
        {"vcmovt.q-1", 0xd2a18088u, 0, 0, 0x00, 0x00, {0x396258b5u, 0x04f2d045u, 0x04f2d045u, 0x25e042eeu, 0x25e042eeu, 0xe5a953bdu, 0xe5a953bdu}},
        {"vcmovt.q-6", 0xd2a68088u, 0, 0, 0x00, 0x00, {0xa1a8140fu, 0x22ced953u, 0x9916f3f9u, 0xe86cd84du, 0xba4407f5u, 0xf7b0fe70u, 0x60fbb374u}},
        {"vqmul.q", 0xf2818088u, 0, 0, 0x00, 0x00, {0xc6cb453eu, 0x482c9a8au, 0x24c72c35u, 0x38814ff7u, 0x2c1be245u, 0xcafa13d3u, 0xa5897389u}},
        {"vcrsp.t", 0xf2818008u, 0, 0, 0x00, 0x00, {0x83d3b7e2u, 0xf8204726u, 0xf3dd88f4u, 0x41cba32fu, 0x60666b45u, 0xca2f8b8du, 0x9b7eea29u}},
        {"vrot.q", 0xf3a48088u, 0, 0, 0x00, 0x00, {0x32d1bb98u, 0xb3c4c138u, 0x8d676cb8u, 0xb1604dc5u, 0xba366b45u, 0x1029cc79u, 0xb036b179u}},
        {"vtfm4.q", 0xf1848088u, 0, 0, 0x00, 0x00, {0x6ad52584u, 0x354d7074u, 0xd8c3a5acu, 0x363587d1u, 0x36858c29u, 0x681d0995u, 0xec61fd85u}},
        {"vhtfm4.q", 0xf1848008u, 0, 0, 0x00, 0x00, {0x13733a7cu, 0x511b82d9u, 0x91241f31u, 0x879eaf69u, 0xce6562d1u, 0xdafe2bffu, 0x2077bb97u}},
        {"vsge.q", 0x6f018088u, 1, 0, 0x00, 0x00, {0xf07d95d8u, 0x4b77a748u, 0x14d31205u, 0x365b9ee8u, 0xcd7a9ab8u, 0x089fec28u, 0x7affad20u}},
        {"vslt.q", 0x6f818088u, 1, 0, 0x00, 0x00, {0xc634eb08u, 0x2a8f2568u, 0x5a237a45u, 0x1ae11a88u, 0x8d7cc9d8u, 0x5f95fcfdu, 0x1c04d855u}},
        {"vscmp.q", 0x6e818088u, 1, 0, 0x00, 0x00, {0xbe2bc465u, 0xd8b99bf5u, 0x53d21265u, 0xa7580668u, 0x753af355u, 0x9b49a895u, 0xc1e99478u}},
        {"vt4444.q", 0xd0598088u, 2, 0, 0x00, 0x00, {0x101057d5u, 0x991bddc3u, 0xec4dde19u, 0x17a9e5e5u, 0x86f5c1c5u, 0x31728e98u, 0x1257cb16u}},
        {"vt5551.q", 0xd05a8088u, 2, 0, 0x00, 0x00, {0x305a3bcau, 0x354cc5b4u, 0x4fa55950u, 0x4a2e1165u, 0x279ba205u, 0xc5f5f450u, 0x49810ca0u}},
        {"vt5650.q", 0xd05b8088u, 2, 0, 0x00, 0x00, {0xb4efc8c8u, 0x016c1bd9u, 0x5c830614u, 0x1e1d5645u, 0xb8dcab45u, 0x06a767bdu, 0x386b4b28u}},
        {"vh2f.s", 0xd0330008u, 2, 0, 0x00, 0x00, {0x5f20c87du, 0x244dd17du, 0x83e9035du, 0xa0101845u, 0x98974c05u, 0x99627e64u, 0xf32ef9c1u}},
        {"vh2f.p", 0xd0330088u, 2, 0, 0x00, 0x00, {0x25a5624cu, 0xc4b5468bu, 0xfba369beu, 0xb35cf185u, 0xe1d21585u, 0x7b97f764u, 0x9193a398u}},
        {"vc2i.s", 0xd0390008u, 2, 0, 0x0c, 0x80, {0x5558f6b3u, 0x400e3ba5u, 0x35aa20a5u, 0xc8338a85u, 0x4f7bb285u, 0x0a4af4a1u, 0xf3a2f83du}},
        {"vuc2i.s", 0xd0380008u, 2, 0, 0x0c, 0x80, {0x0bdb9b29u, 0x348fb375u, 0x65ae5165u, 0xeff646e5u, 0x96a80dc5u, 0x3c4d6605u, 0xf296f900u}},
        {"vus2i.s", 0xd03a0008u, 2, 0, 0x0c, 0x80, {0x5972004cu, 0x257178a5u, 0x3f5505a5u, 0x2622a445u, 0xc182acc5u, 0x23597c2au, 0x6cfae4e6u}},
        {"vus2i.p", 0xd03a0088u, 2, 0, 0x08, 0x80, {0xb6083ef8u, 0x783041d5u, 0x9c99f12cu, 0xee0e9585u, 0xac56b2c5u, 0xdfad538au, 0xd9762347u}},
        {"vs2i.s", 0xd03b0008u, 2, 0, 0x0c, 0x80, {0x46a59013u, 0xd217c4e5u, 0x57510d25u, 0x026d1d45u, 0x8dd552c5u, 0x8082938bu, 0xf6b659aau}},
        {"vs2i.p", 0xd03b0088u, 2, 0, 0x08, 0x80, {0x6d57d432u, 0x7706cc8du, 0xaf53f812u, 0xcfe36d45u, 0x96c04e05u, 0x4beac827u, 0xb4b0835bu}},
        {"vi2uc.q", 0xd03c8088u, 2, 0, 0x00, 0x00, {0xd08e0c4du, 0xf10320bfu, 0x7a389f6bu, 0xe7158bc5u, 0x73aa03a5u, 0xfe26d364u, 0xc5d7ddf9u}},
        {"vi2c.q", 0xd03d8088u, 2, 0, 0x00, 0x00, {0x3c15e2a3u, 0x80a8d8c4u, 0xbb988412u, 0x3d9946d5u, 0xdacd5c45u, 0x7ebf012cu, 0x3ac28b7au}},
        {"vi2us.p", 0xd03e0088u, 2, 0, 0x08, 0x80, {0x10b2db86u, 0xe6be9fa6u, 0x956452a6u, 0x718e4a45u, 0x9c4c5715u, 0x63e5ce00u, 0x79b074aeu}},
        {"vi2us.q", 0xd03e8088u, 2, 0, 0x00, 0x00, {0xd4d68bb7u, 0xeba2ba18u, 0x6a5cc856u, 0xb1b423a5u, 0xfbd84655u, 0xb7779c05u, 0x277f1f5cu}},
        {"vi2s.p", 0xd03f0088u, 2, 0, 0x08, 0x80, {0x0a43eb87u, 0xce47402bu, 0xa3a34667u, 0x98de7925u, 0xffaaad65u, 0xf563606du, 0xbb880333u}},
        {"vi2s.q", 0xd03f8088u, 2, 0, 0x00, 0x00, {0x76f21b11u, 0xfbf36082u, 0xfe1b3dd3u, 0x0228ab05u, 0xa767c885u, 0x794455c6u, 0xa490b5a4u}},
        {"vi2f.q", 0xd2838088u, 2, 0, 0x00, 0x00, {0x3e270643u, 0xc988ec77u, 0x3eec8cbau, 0x33e95e85u, 0xc1ab0be5u, 0xa833ff37u, 0xd396b7ebu}},
        {"vrndi.s", 0xd0210008u, 2, 0, 0x00, 0x00, {0xd2a8d3f5u, 0xfbd2b645u, 0xfbd2b645u, 0xfbd2b645u, 0xfbd2b645u, 0xf30a8005u, 0xf30a8005u}},
        {"vrndi.q", 0xd0218088u, 2, 0, 0x00, 0x00, {0x361d3c24u, 0x7bf46285u, 0x7bf46285u, 0x7bf46285u, 0x7bf46285u, 0xab8db485u, 0xab8db485u}},
        {"vrndf1.s", 0xd0220008u, 2, 0, 0x00, 0x00, {0xe3532f71u, 0x0da8d845u, 0x0da8d845u, 0x0da8d845u, 0x0da8d845u, 0x714e38c1u, 0x714e38c1u}},
        {"vrndf1.q", 0xd0228088u, 2, 0, 0x00, 0x00, {0x0b854533u, 0x76c73ca5u, 0x76c73ca5u, 0x76c73ca5u, 0x76c73ca5u, 0x32a56c81u, 0x32a56c81u}},
        {"vrndf2.q", 0xd0238088u, 2, 0, 0x00, 0x00, {0xdb4c4293u, 0x97976a45u, 0x97976a45u, 0x97976a45u, 0x97976a45u, 0xe32504fcu, 0xe32504fcu}},
        {"vrnds.s", 0xd0200000u, 2, 1, 0x00, 0x00, {0xebf57c55u, 0xd12f2201u, 0x7f0a6569u, 0x04e55a45u, 0xc101a685u, 0x1a48ab99u, 0x26ba79c1u}},
        {"vmmov.q", 0xf3808088u, 0, 2, 0x00, 0x00, {0x3313b469u, 0xc80b7bb4u, 0xc80b7bb4u, 0x12a6ce65u, 0x12a6ce65u, 0xbf8f5693u, 0xbf8f5693u}},
        {"vmidt.q", 0xf3838088u, 0, 2, 0x00, 0x00, {0x8e2caf48u, 0xe36fe8bdu, 0xe36fe8bdu, 0x372b7605u, 0x372b7605u, 0x902ce538u, 0x902ce538u}},
        {"vmscl.q", 0xf2048088u, 0, 2, 0x00, 0x00, {0xe6278d6du, 0xbcc757f3u, 0xbcc757f3u, 0xffa3709du, 0xffa3709du, 0x97f05ddcu, 0x97f05ddcu}},
        {"vmmul.q", 0xf004a088u, 0, 2, 0x00, 0x00, {0xdcdb57f1u, 0xd4fad825u, 0xb331aaf6u, 0xdfa2e77eu, 0x44a6bdbcu, 0xca6be944u, 0x58a08111u}},
        {"vdiv.t", 0x63818008u, 0, 0, 0x00, 0x00, {0xae8a1c0cu, 0xb95b4625u, 0x736855d4u, 0x86ed098du, 0x77398bd9u, 0x9b5ec815u, 0xbf5f0475u}},
        {"vscl.t", 0x65018008u, 0, 0, 0x00, 0x00, {0xfbe4af70u, 0x90be1e58u, 0xddb71dd2u, 0x5aa4f15au, 0x4ae5041cu, 0x4937e250u, 0x43527624u}},
        {"vhdp.p", 0x66010088u, 0, 0, 0x00, 0x00, {0xb654f73du, 0xe2f8caedu, 0xb9451814u, 0x9951b2feu, 0xf7ad9b19u, 0x9e740e28u, 0x623d81c0u}},
        {"vhdp.t", 0x66018008u, 0, 0, 0x00, 0x00, {0x5dbfaff8u, 0xa6fc0dd7u, 0x83ac18edu, 0x570371b3u, 0x69a3e345u, 0x7f02064au, 0xfebf0829u}},
        {"vdet.t", 0x67018008u, 0, 0, 0x00, 0x00, {0x16356479u, 0x61169946u, 0x77bd9d74u, 0xda40fdb2u, 0x69a3e345u, 0xa12b9af7u, 0xfebf0829u}},
        {"vdet.q", 0x67018088u, 0, 0, 0x00, 0x00, {0x1189d7adu, 0x383b0019u, 0x77bd9d74u, 0x0cd885bbu, 0x69a3e345u, 0x3227985eu, 0xfebf0829u}},
        {"vdot.p", 0x64810088u, 0, 0, 0x00, 0x00, {0x3330f889u, 0x6c8c8d66u, 0x9bc2a521u, 0x96c92e17u, 0xf7ad9b19u, 0xb66904e8u, 0x916f9ef5u}},
        {"vdot.t", 0x64818008u, 0, 0, 0x00, 0x00, {0xa7da2708u, 0x2c324893u, 0x83ac18edu, 0x88b91d32u, 0x69a3e345u, 0xf980cac3u, 0xfebf0829u}},
        {"vsge.t", 0x6f018008u, 1, 0, 0x00, 0x00, {0xf46730edu, 0x82a11d68u, 0xbb177515u, 0x84180c90u, 0x84180c90u, 0xa3a52a45u, 0xcb7c2a10u}},
        {"vslt.t", 0x6f818008u, 1, 0, 0x00, 0x00, {0xfcc664c0u, 0x7b6f3480u, 0xb3001ecdu, 0x82e5bf38u, 0x82e5bf38u, 0x6fecc2f5u, 0x1376efb0u}},
        {"vscmp.t", 0x6e818008u, 1, 0, 0x00, 0x00, {0x94275c6du, 0x0d6a6a4du, 0xfd5e9d7du, 0x6132394du, 0xaa740de5u, 0xb255e1f5u, 0xf26eca1du}},
        {"vmin.t", 0x6d018008u, 1, 0, 0x00, 0x00, {0xc0b1a2e1u, 0xc648c2b8u, 0x54c31bf1u, 0x3fe87dc8u, 0x316b35c8u, 0x6a20342du, 0x5d1aa7e4u}},
        {"vmax.t", 0x6d818008u, 1, 0, 0x00, 0x00, {0x00c26394u, 0xee4941dau, 0xf0672c8au, 0x839004a6u, 0x7dff0603u, 0x450c6931u, 0xd5d64961u}},
        {"vsbn.s-word", 0x61010008u, 2, 0, 0x00, 0x00, {0xa2fa20b6u, 0xc1c799e8u, 0x36934c60u, 0xc1f6a0c5u, 0x9eecbd15u, 0xe222ebaau, 0xbf72cff1u}},
        {"vmov.t", 0xd0008008u, 0, 0, 0x00, 0x00, {0x2536acccu, 0xffd888fau, 0xb2792b0fu, 0x1057ad65u, 0x94882225u, 0x6e6583ddu, 0x3fa4082cu}},
        {"vabs.t", 0xd0018008u, 0, 0, 0x00, 0x00, {0x57c2454cu, 0xd9835444u, 0xfbdb80edu, 0xca610665u, 0xa26ced25u, 0xe61eced0u, 0x068f1facu}},
        {"vneg.t", 0xd0028008u, 0, 0, 0x00, 0x00, {0x3f2ce14cu, 0x830042fau, 0xfc98140fu, 0x6f633965u, 0xbc6fed25u, 0xaad0ffc5u, 0x5c897b8cu}},
        {"vsat0.t", 0xd0048008u, 0, 0, 0x00, 0x00, {0x4b814fa8u, 0x4963d0fau, 0xf8bf93aeu, 0x57a685c5u, 0x909e35a5u, 0x5d4ef378u, 0x3b8208a4u}},
        {"vsat1.t", 0xd0058008u, 0, 0, 0x00, 0x00, {0xdbe6ddecu, 0x1dd032e3u, 0x02087ef7u, 0x3839e7e5u, 0x909e35a5u, 0xe39392b0u, 0xbaadc46cu}},
        {"vidt.p", 0xd0030088u, 0, 0, 0x00, 0x00, {0x717a16b8u, 0x2ad52c3du, 0x2ad52c3du, 0xdfaeb5c5u, 0xdfaeb5c5u, 0xce63c168u, 0xce63c168u}},
        {"vidt.q", 0xd0038088u, 0, 0, 0x00, 0x00, {0x7730e938u, 0x1541c4bdu, 0x1541c4bdu, 0x719a6a05u, 0x719a6a05u, 0x6ee2ab08u, 0x6ee2ab08u}},
        {"vzero.q", 0xd0068088u, 0, 0, 0x00, 0x00, {0xf1fc1875u, 0xfb8554c5u, 0xfb8554c5u, 0x02187e45u, 0x02187e45u, 0x3e31cd75u, 0x3e31cd75u}},
        {"vone.q", 0xd0078088u, 0, 0, 0x00, 0x00, {0x8aa7a695u, 0xbc53eba5u, 0xbc53eba5u, 0xaef42945u, 0xaef42945u, 0x14ef2890u, 0x14ef2890u}},
        {"vrcp.p", 0xd0100088u, 0, 0, 0x00, 0x00, {0x81a85d8eu, 0x88a1c546u, 0x999c11a2u, 0x154ca195u, 0xd4fc84c5u, 0x62587215u, 0xe9c2daf5u}},
        {"vrcp.t", 0xd0108008u, 0, 0, 0x00, 0x00, {0x243704acu, 0x95fcfcfeu, 0xefa6791eu, 0xcc639ba5u, 0x4a2f30e5u, 0xd42e2b65u, 0x9ece432du}},
        {"vnrcp.t", 0xd0188008u, 0, 0, 0x00, 0x00, {0x08f9af2cu, 0x76c8977eu, 0xe4d2539eu, 0x6be8f7a5u, 0x39b475e5u, 0x8e6b18bdu, 0xa60e2a45u}},
        {"vnsin.q", 0xd01a8088u, 0, 0, 0x00, 0x00, {0x058cf131u, 0x7068692cu, 0xe1afadd8u, 0x7f6485d5u, 0xe1903d45u, 0x5ef30ec5u, 0xf15b1f75u}},
        {"vrexp2.t", 0xd01c8008u, 0, 0, 0x00, 0x00, {0x307457e7u, 0xc2a72fe5u, 0xf2d27b79u, 0xb3553a95u, 0xeb7a8965u, 0x01937d91u, 0x9b22e4edu}},
        {"vsgn.p", 0xd04a0088u, 0, 0, 0x00, 0x00, {0xad5f53a8u, 0x3df5aab8u, 0x01b4d6b8u, 0xecd4f3c5u, 0x40a724c5u, 0x6aefc035u, 0x59c30890u}},
        {"vsgn.t", 0xd04a8008u, 0, 0, 0x00, 0x00, {0xe41903e5u, 0x44da87e8u, 0x951bcbe5u, 0x2ade652du, 0x4c45316du, 0x58de5dbdu, 0x7b977815u}},
        {"vocp.t", 0xd0448008u, 0, 0, 0x00, 0x00, {0xca174940u, 0x112c2f8eu, 0x9550bfeeu, 0x01de8e09u, 0xa3519725u, 0xbe9c5b98u, 0x17592a75u}},
        {"vf2iz.t", 0xd2258008u, 0, 0, 0x00, 0x00, {0x3f70a8eau, 0x46c9c144u, 0x59ebbb28u, 0xc22634e5u, 0x6b87e685u, 0xecc19fddu, 0x23096079u}},
        {"vi2f.t", 0xd2838008u, 2, 0, 0x00, 0x00, {0x54c6ec73u, 0xd008320cu, 0xfa12b134u, 0xb82afe65u, 0x3fd282d5u, 0x9e5b78cfu, 0x501b48acu}},
        {"vcmovt.t-1", 0xd2a18008u, 0, 0, 0x00, 0x00, {0x396258b5u, 0xe490ef25u, 0xe490ef25u, 0x446c9b92u, 0x446c9b92u, 0xa2669b4du, 0xa2669b4du}},
        {"vcmovt.t-6", 0xd2a68008u, 0, 0, 0x00, 0x00, {0xa1a8140fu, 0xf1f1283bu, 0xdf643bf9u, 0xa155ed48u, 0x4c675497u, 0xb27c7c20u, 0x67d8fd05u}},
        {"vrndi.p", 0xd0210088u, 2, 0, 0x00, 0x00, {0x39907344u, 0x2e859495u, 0x2e859495u, 0x2e859495u, 0x2e859495u, 0x078af6d5u, 0x078af6d5u}},
        {"vrndi.t", 0xd0218008u, 2, 0, 0x00, 0x00, {0xd44ba8afu, 0x3ea79cc5u, 0x3ea79cc5u, 0x3ea79cc5u, 0x3ea79cc5u, 0x0d01bc85u, 0x0d01bc85u}},
        {"vrndf1.p", 0xd0220088u, 2, 0, 0x00, 0x00, {0x4bea1026u, 0x1be4f945u, 0x1be4f945u, 0x1be4f945u, 0x1be4f945u, 0x5d2432b9u, 0x5d2432b9u}},
        {"vrndf1.t", 0xd0228008u, 2, 0, 0x00, 0x00, {0x3242ab2eu, 0x444ce8d5u, 0x444ce8d5u, 0x444ce8d5u, 0x444ce8d5u, 0xe40be959u, 0xe40be959u}},
        {"vrndf2.s", 0xd0230008u, 2, 0, 0x00, 0x00, {0x5cfc074cu, 0x03d2b3a5u, 0x03d2b3a5u, 0x03d2b3a5u, 0x03d2b3a5u, 0xfadc321cu, 0xfadc321cu}},
        {"vcst.t", 0xd0628008u, 0, 0, 0x00, 0x00, {0x5b9c6f8eu, 0x73432015u, 0x73432015u, 0x73432015u, 0x73432015u, 0xa6b65c4fu, 0xa6b65c4fu}},
        {"vcst.q", 0xd0628088u, 0, 0, 0x00, 0x00, {0xa974462du, 0xaa8a8285u, 0xaa8a8285u, 0xaa8a8285u, 0xaa8a8285u, 0x27c7cbfeu, 0x27c7cbfeu}},
        {"vrot.p", 0xf3a10088u, 0, 0, 0x00, 0x00, {0xc39135f8u, 0x8d749b08u, 0x46b42b88u, 0x30ce7cc5u, 0x4c695b45u, 0xbd84d625u, 0x6a050b75u}},
        {"vrot.t", 0xf3a68008u, 0, 0, 0x00, 0x00, {0x41f7ddf0u, 0x46e0cea8u, 0x14f958e8u, 0xd8428145u, 0xddf3d3c5u, 0x707aa429u, 0x1103a3a9u}},
        {"vtfm2.p", 0xf0840088u, 0, 0, 0x00, 0x00, {0x80bbe79cu, 0x44054b16u, 0x74676fb0u, 0xef9f4236u, 0x70624918u, 0xf27c4c08u, 0xe107ca35u}},
        {"vhtfm2.p", 0xf0840008u, 0, 0, 0x00, 0x00, {0x2da5c4e2u, 0x064651a7u, 0xb393609eu, 0x6e7d036fu, 0x4d1aa945u, 0x536bb450u, 0xe107ca35u}},
        {"vtfm3.t", 0xf1048008u, 0, 0, 0x00, 0x00, {0x878a9277u, 0xab72f8f5u, 0x5ee56305u, 0x582136a4u, 0x7a958374u, 0x172fb49bu, 0x9b58aa5bu}},
        {"vhtfm3.t", 0xf1040088u, 0, 0, 0x00, 0x00, {0x7893e291u, 0x4cc658a2u, 0xb5998d8au, 0xc3f9ba51u, 0x3505f529u, 0x68b4c870u, 0xa3834714u}},
        {"vcrsp.t-ds", 0xf2818000u, 0, 0, 0x00, 0x00, {0x4d69d3fdu, 0xcc458163u, 0xd4b68654u, 0x395da336u, 0x626b18c5u, 0xd6c9cc63u, 0xe2504678u}},
        {"vcrsp.t-dt", 0xf2818001u, 0, 0, 0x00, 0x00, {0x8aba9217u, 0x57c615f8u, 0x7c7c6854u, 0xe833c458u, 0xe837d8c5u, 0xd0b07c3fu, 0x6bcfdff8u}},
        {"vqmul.q-ds", 0xf2818080u, 0, 0, 0x00, 0x00, {0x94d2db22u, 0xbe936b2cu, 0x24c72c35u, 0xc95defecu, 0x2c1be245u, 0x0449e258u, 0x4a7cff39u}},
        {"vqmul.q-dt", 0xf2818081u, 0, 0, 0x00, 0x00, {0x3405e10eu, 0xb8ac0fbeu, 0x24c72c35u, 0xec72a36eu, 0x2c1be245u, 0xe617ead9u, 0x1982a3b9u}},
        {"vmmov.p", 0xf3800088u, 0, 2, 0x00, 0x00, {0x34c86a15u, 0x7163dc40u, 0xba80fe5du, 0xdb225dc5u, 0xad0fe9e5u, 0x501da564u, 0xc9c22684u}},
        {"vmmov.t", 0xf3808008u, 0, 2, 0x00, 0x00, {0x75a08bc1u, 0x8172b4adu, 0x8172b4adu, 0x4e3c9465u, 0x4e3c9465u, 0x27fe08bdu, 0x27fe08bdu}},
        {"vmidt.p", 0xf3830088u, 0, 2, 0x00, 0x00, {0xed08221du, 0xdb5cb9c5u, 0xdb5cb9c5u, 0x78fb34c5u, 0x78fb34c5u, 0xf5585f4cu, 0xf5585f4cu}},
        {"vmidt.t", 0xf3838008u, 0, 2, 0x00, 0x00, {0x700bc842u, 0x5c981779u, 0x5c981779u, 0x883b0385u, 0x883b0385u, 0x12b978d6u, 0x12b978d6u}},
        {"vmzero.t", 0xf3868008u, 0, 2, 0x00, 0x00, {0x5965c143u, 0xf1fbe915u, 0xf1fbe915u, 0x01908315u, 0x01908315u, 0x4b4ff853u, 0x4b4ff853u}},
        {"vmzero.q", 0xf3868088u, 0, 2, 0x00, 0x00, {0xf1fc1875u, 0xfb8554c5u, 0xfb8554c5u, 0x02187e45u, 0x02187e45u, 0xe6e3b955u, 0xe6e3b955u}},
        {"vmone.p", 0xf3870088u, 0, 2, 0x00, 0x00, {0xe76d9d20u, 0xab049fd5u, 0xab049fd5u, 0xe66aece5u, 0xe66aece5u, 0xffff54f1u, 0xffff54f1u}},
        {"vmone.q", 0xf3878088u, 0, 2, 0x00, 0x00, {0x8aa7a695u, 0xbc53eba5u, 0xbc53eba5u, 0xaef42945u, 0xaef42945u, 0x3b1bfde4u, 0x3b1bfde4u}},
        {"vmscl.p", 0xf2040088u, 0, 2, 0x00, 0x00, {0x7ce95fddu, 0x4c9ccffbu, 0xd3f4c362u, 0x59890afau, 0x68ebf38cu, 0x87ab2271u, 0x9efb3318u}},
        {"vmscl.t", 0xf2048008u, 0, 2, 0x00, 0x00, {0x81c63d66u, 0xa3b2e417u, 0xa3b2e417u, 0x889031f1u, 0x889031f1u, 0x6141c32bu, 0x6141c32bu}},
        {"vmmul.p", 0xf0042088u, 0, 2, 0x00, 0x00, {0x88a39c91u, 0x63c3634eu, 0xf17e630cu, 0xec7e4af2u, 0x5bc4cdd1u, 0xa97dca18u, 0x9bc87d15u}},
        {"vmmul.t", 0xf004a008u, 0, 2, 0x00, 0x00, {0x02dbab35u, 0xd5c0b31bu, 0x89098ee5u, 0x211abfeeu, 0xa3caac27u, 0xc5c515c8u, 0x402f01a0u}},
    };
    return check_prefix_form_rows(forms, sizeof(forms) / sizeof(forms[0]), 0);
}

/* PSP-VFPU-PREFIX-004. The two hashes at the end are vsbz.s and vlgb.s of 32 values, among them every kind of special one. */
static int check_vfpu_prefix_rest_measured(void) {
    static const struct prefix_form forms[] = {
        {"vcmp.s", 0x6c010000u, 0, CC, 0x00, 0x00, {0xad8cd423u, 0x9a2788a5u, 0xe8d00ccdu, 0xc5e33605u, 0x7dce4119u, 0x48690e81u, 0x7f963b29u}},
        {"vcmp.p", 0x6c010080u, 0, CC, 0x00, 0x00, {0xe3a478d3u, 0x90f67a0du, 0x7c3415c5u, 0x8e3ddf5du, 0x64fa48c7u, 0x29b8fea1u, 0x264789f9u}},
        {"vcmp.t", 0x6c018000u, 0, CC, 0x00, 0x00, {0xe864234bu, 0xb03eaf05u, 0xc0f748b5u, 0x39745bf5u, 0x434c02e7u, 0xe28a7fb9u, 0xad360459u}},
        {"vcmp.q", 0x6c018080u, 0, CC, 0x00, 0x00, {0x99d3c4bbu, 0x423fd9f5u, 0xbdbf0bd1u, 0x736b8a05u, 0x28fbee65u, 0x300adaa1u, 0xc3909137u}},
        {"vsub.p", 0x60810088u, 0, PLAIN, 0x00, 0x00, {0x92d09ecdu, 0xbb0d0902u, 0xc3bc2cf8u, 0x7de23adau, 0xd11a3684u, 0xabb9265du, 0x7bee8354u}},
        {"vmul.t", 0x64018008u, 0, PLAIN, 0x00, 0x00, {0x6b0405eau, 0xc38c4116u, 0x68800de8u, 0x1b007f43u, 0x28e4111cu, 0xba817015u, 0xd5f82981u}},
        {"vscl.p", 0x65010088u, 1, PLAIN, 0x00, 0x00, {0xea82eb49u, 0x00b12745u, 0xb041f945u, 0x1fb01f45u, 0x72961cc2u, 0x3c8b2b65u, 0x3c8b2b65u}},
        {"vmov.p", 0xd0000088u, 0, PLAIN, 0x00, 0x00, {0xf869e114u, 0xe51e25f0u, 0xc276075fu, 0x2c0967c5u, 0x8649fd45u, 0x2a1c4f85u, 0xc08ce864u}},
        {"vneg.s", 0xd0020008u, 0, PLAIN, 0x00, 0x00, {0x3aa23f3bu, 0xc7d75125u, 0xae018a8du, 0xeed07465u, 0xdf139c75u, 0x95416568u, 0x99bf3e65u}},
        {"vneg.p", 0xd0020088u, 0, PLAIN, 0x00, 0x00, {0x83228c14u, 0x1c6227f0u, 0x42dadc5fu, 0xee4567c5u, 0x18dada45u, 0x71d530d5u, 0xe39e8b85u}},
        {"vabs.s", 0xd0010008u, 0, PLAIN, 0x00, 0x00, {0x80afe63bu, 0xef52c725u, 0x4a52bb0du, 0xb1d3c165u, 0xdf139c75u, 0xf754c9fdu, 0x2f285f65u}},
        {"vabs.p", 0xd0010088u, 0, PLAIN, 0x00, 0x00, {0xd7519814u, 0xaf5d36f0u, 0x3f48316bu, 0x95a6e7c5u, 0x23b40b45u, 0xccbf9ba8u, 0xfd3d2cc8u}},
        {"vsat1.p", 0xd0050088u, 0, PLAIN, 0x00, 0x00, {0xff766879u, 0x28cc1000u, 0xd545aaceu, 0x7031a4c5u, 0x9ae6e345u, 0x2d948e68u, 0x26738ee4u}},
        {"vmax.s", 0x6d810008u, 0, PLAIN, 0x00, 0x00, {0x0528153du, 0x357747c0u, 0xc0ba12fcu, 0x735fbdc0u, 0x0f303225u, 0xc6e094f5u, 0xaa704735u}},
        {"vmin.p", 0x6d010088u, 0, PLAIN, 0x00, 0x00, {0xc6291d5au, 0x5f1e8ee5u, 0x7367dedau, 0x848b69a5u, 0x6e8631f7u, 0x8084b9c5u, 0xe8086086u}},
        {"vsge.s", 0x6f010008u, 1, PLAIN, 0x00, 0x00, {0x986e387du, 0x24e2e04du, 0x24e2e04du, 0x147ea380u, 0x147ea380u, 0x8c6312f8u, 0x8c6312f8u}},
        {"vsge.p", 0x6f010088u, 1, PLAIN, 0x00, 0x00, {0x18160975u, 0x94c13015u, 0xd6fd7fe8u, 0xe2613958u, 0xe2613958u, 0x798cbd38u, 0x798cbd38u}},
        {"vslt.p", 0x6f810088u, 0, PLAIN, 0x00, 0x00, {0x9a394dc8u, 0xbd155275u, 0x622e89e8u, 0x75df5d85u, 0x8d32b745u, 0x6703c9f5u, 0xfe2b5b28u}},
        {"vscmp.s", 0x6e810008u, 0, PLAIN, 0x00, 0x00, {0xc291c1fdu, 0x5b0a404du, 0xfa64ffcdu, 0xdba850cdu, 0xa245d14du, 0x6a3a4db5u, 0x3b6042e0u}},
        {"vcmovt.s-0", 0xd2a00008u, 0, PLAIN, 0x00, 0x00, {0xaad36fbbu, 0xddc3dba5u, 0x6b881f0du, 0x34e760cdu, 0xfe762b39u, 0x3097e3b8u, 0x025fc672u}},
        {"vcmovt.s-1", 0xd2a10008u, 0, PLAIN, 0x00, 0x00, {0x396258b5u, 0xdf93b025u, 0xdf93b025u, 0xf1954785u, 0xf1954785u, 0x4329ac70u, 0x4329ac70u}},
        {"vcmovt.p-6", 0xd2a60088u, 0, PLAIN, 0x00, 0x00, {0xaad36fbbu, 0x187d15e5u, 0x15be3e70u, 0x7d8d31d0u, 0xd9d3ea16u, 0x266147f0u, 0x251e88ceu}},
        {"vcmovt.t-0", 0xd2a08008u, 0, PLAIN, 0x00, 0x00, {0x2536acccu, 0xffd888fau, 0xb2792b0fu, 0xeb5e7280u, 0x5244bb2fu, 0x9e923270u, 0xb7e13137u}},
        {"vcmovf.t-1", 0xd2a98008u, 0, PLAIN, 0x00, 0x00, {0x2536acccu, 0xffd888fau, 0xb2792b0fu, 0xeb5e7280u, 0x5244bb2fu, 0x9e923270u, 0xb7e13137u}},
        {"vcmovf.t-6", 0xd2ae8008u, 0, PLAIN, 0x00, 0x00, {0xc90b08fau, 0xea67c870u, 0x36ec70cbu, 0x4049d51au, 0xf73ca23au, 0x5f16a395u, 0xde87d6d0u}},
        {"vtfm2.p", 0xf0840088u, 0, PLAIN, 0x00, 0x00, {0x80bbe79cu, 0x44054b16u, 0x74676fb0u, 0xef9f4236u, 0x70624918u, 0x110a3bf5u, 0x7742c068u}},
        {"vhtfm2.p", 0xf0840008u, 0, PLAIN, 0x00, 0x00, {0x2da5c4e2u, 0x064651a7u, 0xb393609eu, 0x6e7d036fu, 0x4d1aa945u, 0x6c59c1a6u, 0x10a4d935u}},
        {"vtfm3.t", 0xf1048008u, 0, PLAIN, 0x00, 0x00, {0x878a9277u, 0xab72f8f5u, 0x5ee56305u, 0x582136a4u, 0x7a958374u, 0x5321d629u, 0xc7812fb9u}},
        {"vhtfm3.t", 0xf1040088u, 0, PLAIN, 0x00, 0x00, {0x7893e291u, 0x4cc658a2u, 0xb5998d8au, 0xc3f9ba51u, 0x3505f529u, 0x5914c68fu, 0x664acab7u}},
        {"vscl.t-r1", 0x65218008u, 0, PLAIN, 0x00, 0x00, {0x7339d564u, 0x17493079u, 0x000a91adu, 0x98396b12u, 0xd4595a79u, 0xb7688215u, 0xe21a6895u}},
        {"vscl.q-r1", 0x65218088u, 0, PLAIN, 0x00, 0x00, {0x8ab5d988u, 0x20a249e4u, 0x6f7cc8c5u, 0x878cf725u, 0xa2ce1ff9u, 0x32c30af8u, 0x38e7b380u}},
        {"vscl.q-r2", 0x65418088u, 0, PLAIN, 0x00, 0x00, {0x0bedf851u, 0x0cccf458u, 0x4884e225u, 0xea3a2f58u, 0xe7764b15u, 0xd6738d65u, 0xfde59858u}},
        {"vscl.q-r3", 0x65618088u, 0, PLAIN, 0x00, 0x00, {0x81ebf194u, 0x866047f3u, 0xc7f2d125u, 0x3fab88a5u, 0x0a917995u, 0x623e045au, 0x8db6f5abu}},
        {"vrcp.q-03", 0xd010a380u, 0, PLAIN, 0x00, 0x00, {0xecd545a6u, 0x008242eau, 0xb2c19dbeu, 0xef4d1775u, 0xc0ec43c5u, 0xc48da57cu, 0xb9321649u}},
        {"vrcp.q-30", 0xd010a083u, 0, PLAIN, 0x00, 0x00, {0x27a30020u, 0x7f69808au, 0x6798fd62u, 0x6b919405u, 0xce42ed95u, 0x6b927222u, 0x0eb4714au}},
        {"vdiv.q-s03", 0x6384a380u, 0, PLAIN, 0x00, 0x00, {0x56f37631u, 0x6b92591cu, 0xb29ac614u, 0xbd8d3c8du, 0x5b15b97du, 0x7bfe592au, 0xcaf979a8u}},
        {"vdiv.q-s30", 0x6384a083u, 0, PLAIN, 0x00, 0x00, {0x1a490a52u, 0x28f0a222u, 0x5db117a2u, 0x69ab9af9u, 0x2e1d3e01u, 0x1d8d37edu, 0x70db2595u}},
        {"vdiv.q-t03", 0x63a38480u, 0, PLAIN, 0x00, 0x00, {0xd45e5ce0u, 0x22095fd1u, 0xf6b2e92du, 0x89fe471cu, 0x5bdcee1cu, 0x05e52448u, 0x158825d7u}},
        {"vqmul.q-s03", 0xf284a380u, 0, PLAIN, 0x00, 0x00, {0x269a2c12u, 0xc3263dd6u, 0x9ee85dd3u, 0xf6e0eaaau, 0x8a22d9b3u, 0x741cb004u, 0x53802412u}},
        {"vcrsp.t-t02", 0xf2a28400u, 0, PLAIN, 0x00, 0x00, {0xef5e6c01u, 0xb3a754a2u, 0x582fabddu, 0xb2cc435eu, 0x61f9a672u, 0x4605bae6u, 0x1b6571a3u}},
        {"vtfm4.q-dt", 0xf1808480u, 0, PLAIN, 0x00, 0x00, {0x2e55e784u, 0xcf91588au, 0x2c1be245u, 0xf2135fdcu, 0x1bf9b9b7u, 0xff92398bu, 0xc50ff725u}},
        {"vtfm4.q-ds", 0xf1848080u, 0, PLAIN, 0x00, 0x00, {0xb1981d8fu, 0x48532a1au, 0xd8c3a5acu, 0xb083600au, 0x36858c29u, 0x56a8b974u, 0xb448e751u}},
        {"vmscl.q-r2", 0xf2448088u, 0, MATRIX, 0x00, 0x00, {0xb6120fbcu, 0x3c92fd6du, 0x3c92fd6du, 0x5707b70fu, 0x5707b70fu, 0x30703e04u, 0x30703e04u}},
        {"vmscl.t-inf", 0xf2218408u, 0, MATRIX, 0x00, 0x00, {0xda9d39e6u, 0xd9026460u, 0x4060fe38u, 0x09f1e4a3u, 0x08b32f60u, 0x13ba8e62u, 0x57419917u}},
        {"vmmov.t", 0xf3808008u, 0, MATRIX, 0x00, 0x00, {0x75a08bc1u, 0x8172b4adu, 0x8172b4adu, 0x4e3c9465u, 0x4e3c9465u, 0xf07ec116u, 0xf07ec116u}},
        {"vmmul.q-ds", 0xf004a080u, 0, MATRIX, 0x00, 0x00, {0xdcdb57f1u, 0x6619c92du, 0x6d8d82deu, 0xd5af0876u, 0x71399394u, 0x0276be67u, 0x380e8b8fu, 0x69446d4du}},
        {"vmmul.q-dt", 0xf000a480u, 0, MATRIX, 0x00, 0x00, {0xe1f7a9deu, 0x73e44356u, 0x73e44356u, 0x5974bd44u, 0x5974bd44u, 0x7a6eee0du, 0x7a6eee0du, 0x56d95e3du}},
        {"vmscl.q-e", 0xf204a080u, 0, MATRIX, 0x00, 0x00, {0xfa3f6dc5u, 0x2f795283u, 0xf321d4d3u, 0x0e6945c7u, 0x09e6335eu, 0x2902ec5du, 0xc10e84adu, 0xf36e8c0du}},
        {"vmscl.q-k00", 0xf2008480u, 0, MATRIX, 0x00, 0x00, {0x768676c7u, 0x78abeb9eu, 0x781e80c5u, 0xb10955ffu, 0x27259b97u, 0x728e11a9u, 0x46a2e631u, 0x67b401a5u}},
        {"vmscl.q-k33", 0xf2638480u, 0, MATRIX, 0x00, 0x00, {0x772f16fdu, 0x6bd6cb0du, 0x6bd6cb0du, 0x8986c75cu, 0x8986c75cu, 0x17466e2fu, 0x17466e2fu, 0x16f66139u}},
        {"vmmov.q-e", 0xf380a080u, 0, MATRIX, 0x00, 0x00, {0x58f9a809u, 0x85a0829cu, 0xbf1884ccu, 0x97e6d425u, 0x90738485u, 0xe6420329u, 0xae30e0f1u, 0xfb2b7945u}},
        {"vmmov.t-e", 0xf380a000u, 0, MATRIX, 0x00, 0x00, {0x34032f79u, 0x2fc29fd9u, 0x420c8869u, 0x00d0a1c5u, 0xa00ab125u, 0xac89fa47u, 0x2988ed07u, 0x82fa7a05u}},
    };
    static const uint32_t values[32] = {
        0x00000000u, 0x80000000u, 0x7f800000u, 0xff800000u, 0x00000001u, 0x80000001u, 0x00012345u, 0x00400000u,
        0x007fffffu, 0x807fffffu, 0x00800000u, 0x80800000u, 0x00ffffffu, 0x7f7fffffu, 0xff7fffffu, 0x3f800000u,
        0x3f7fffffu, 0x3f000000u, 0x35800000u, 0x71c00001u, 0x7fc00000u, 0xffc00000u, 0x7fc00001u, 0x7fd55555u,
        0x7fffffffu, 0xffffffffu, 0x7f800001u, 0xff800001u, 0x7f800100u, 0x7f812345u, 0x7fa00000u, 0xffaaaaaau,
    };
    static const uint32_t alone[2][2] = {{0xd0360008u, 0x2e3471efu}, {0xd0370008u, 0xa8700745u}};
    int bad = check_prefix_form_rows(forms, sizeof(forms) / sizeof(forms[0]), 1);
    for (int f = 0; f < 2; f++) {
        uint32_t h = 0x811c9dc5u;
        int ok = 1, rc;
        for (int v = 0; v < 32; v++) {
            CpuState s;
            prefix_form_state(&s, &values[v], 1);
            ok &= prefix_form_lanes(&s, alone[f][0], 1, &rc) && rc == SR_VFPU_COMPUTE;
            h = prefix_forms_hash(h, s.vi[32]);
        }
        CHECKB(bad, ok && h == alone[f][1], "vsbz.s and vlgb.s give the recorded words of 32 values");
    }
    return bad;
}

/* The 91 overlap cells of issue #40 (PSP-3000, 2026-08-15, 20 equal launches, the fixture of pull request #59): matrix,
 * vector and dot forms at .p, .t and .q, no prefix, with the destination apart from the operands, on one, across one
 * or in their columns. A digest is the hash of all 128 registers after the word. Written with the lanes of each column
 * together, vmmul gives another matrix in 8 of them. */
static int check_vfpu_overlap_cells_measured(void) {
    static const uint32_t cells[][2] = {
        {0xf0080084u, 0x5968c9bdu}, {0xf0080080u, 0x2f41f262u}, {0xf0080088u, 0x8e13be34u}, {0xf0080081u, 0x6a0c0778u},
        {0xf0082180u, 0x78f4156eu}, {0xf0000084u, 0x565bab3eu}, {0xf0000080u, 0x39005743u}, {0xf008c004u, 0x8f375f3bu},
        {0xf008c040u, 0x9954c48bu}, {0xf008c008u, 0x4898ec05u}, {0xf008c000u, 0x2c63b4f5u}, {0xf008a100u, 0xe8ce26c5u},
        {0xf040c004u, 0x60f0e7a2u}, {0xf040c040u, 0x2d31f67fu}, {0xf008c084u, 0xe2010621u}, {0xf008c0c0u, 0x2d0d1d10u},
        {0xf008c088u, 0x5a31ac84u}, {0xf040c084u, 0xcf5ca6e0u}, {0xf040c0c0u, 0x45742385u}, {0xf0880084u, 0x4d42f7b8u},
        {0xf0880080u, 0x8d7a8ad9u}, {0xf0880088u, 0x780670d5u}, {0xf08000a0u, 0x0dce2770u}, {0xf0882584u, 0x4e24a5b6u},
        {0xf0800084u, 0xc3c8ad53u}, {0xf0800080u, 0x93988b12u}, {0xf108c004u, 0xa5ed0ff5u}, {0xf108c040u, 0xe1bbcbcfu},
        {0xf108c008u, 0x77aa9dc7u}, {0xf108c000u, 0xe88c4e31u}, {0xf100c020u, 0xa4927199u}, {0xf108a504u, 0xb5a9fa5bu},
        {0xf100c004u, 0xb5a9fa5bu}, {0xf140c040u, 0x9f3c16e1u}, {0xf188c084u, 0x167e93f2u}, {0xf188c0c0u, 0xc01ca65bu},
        {0xf188c088u, 0x73a8eb7bu}, {0xf188c080u, 0xda2c7aeeu}, {0xf180c0a0u, 0x89f0cda2u}, {0xf188a584u, 0xaab0e8a3u},
        {0xf180c084u, 0xf774f362u}, {0xf1c0c0c0u, 0x5a6e2af2u}, {0xf2080084u, 0x6d7c0365u}, {0xf2040080u, 0xa77027ecu},
        {0xf2000080u, 0x9a18e982u}, {0xf2040084u, 0xed52df6du}, {0xf2040081u, 0x4e4b92ccu}, {0xf200c004u, 0x721a00b9u},
        {0xf200c040u, 0x9204569du}, {0xf220c040u, 0x21e93542u}, {0xf204c004u, 0x72fae71fu}, {0xf200c001u, 0xffadd375u},
        {0xf208c084u, 0x99ae921cu}, {0xf204c0c0u, 0xb7df49acu}, {0xf200c0c0u, 0x4e3e0c79u}, {0xf204c084u, 0x5a40113cu},
        {0xf3800084u, 0x912278e3u}, {0xf3800080u, 0x21e93542u}, {0xf3800081u, 0x601a1702u}, {0xf380c004u, 0xd4fb352au},
        {0xf380c040u, 0x21e93542u}, {0xf380c000u, 0xf4f4a08fu}, {0xf380c084u, 0x76b1c2cau}, {0xf380c0c0u, 0x21e93542u},
        {0x64800081u, 0x74e51809u}, {0x64800080u, 0x5870fb5fu}, {0x64808001u, 0x74e51809u}, {0x64808000u, 0x5870fb5fu},
        {0x64808081u, 0x74e51809u}, {0x64808080u, 0x5870fb5fu}, {0x66000081u, 0x74e51809u}, {0x66000080u, 0x5870fb5fu},
        {0x66008001u, 0x74e51809u}, {0x66008000u, 0x5870fb5fu}, {0x66008081u, 0x74e51809u}, {0x66008080u, 0x5870fb5fu},
        {0x65000081u, 0xbca14632u}, {0x65000080u, 0x22f1b692u}, {0x65008001u, 0xc16661f8u}, {0x65008000u, 0x5039ae2eu},
        {0x65008081u, 0xb0fa09b2u}, {0x65008080u, 0xe6b53772u}, {0xf2848001u, 0x67ea2214u}, {0xf2848000u, 0x3559022eu},
        {0xf2848004u, 0xb5a9fa5bu}, {0xf2848081u, 0xafe6b932u}, {0xf2848080u, 0x5a6e2af2u}, {0xf2848084u, 0xf774f362u},
        {0x66848001u, 0x829ee2c5u}, {0x66848000u, 0x43bf61afu}, {0x66848004u, 0x8855f762u},
    };
    int bad = 0;
    for (size_t c = 0; c < sizeof(cells) / sizeof(cells[0]); c++) {
        CpuState s;
        uint32_t h = 0x811c9dc5u;
        int rc;
        setup_identity_compute(&s);
        for (uint32_t i = 0; i < 128u; i++) {
            s.vi[i] = i % 31u == 0u ? 0xffc00000u : i % 29u == 0u ? 0x7fc00001u : i % 23u == 0u ? 0xff800000u :
                      i % 19u == 0u ? 0x7f800000u : i % 17u == 0u ? 0x80000000u : i % 13u == 0u ? 0u :
                      0x3f000000u + i * 0x00800000u;
        }
        const int ok = prefix_form_lanes(&s, cells[c][0], 1, &rc) && rc == SR_VFPU_COMPUTE;
        for (int i = 0; i < 128; i++) h = prefix_forms_hash(h, s.vi[i]);
        if (!ok || h != cells[c][1]) fprintf(stderr, "overlap cell %08x: digest %08x, recorded %08x\n", cells[c][0], h, cells[c][1]);
        CHECKB(bad, ok && h == cells[c][1], "a word with overlapping operands gives the recorded registers");
    }
    return bad;
}

/* Alias and edge-value sweep (issue #326): every census form the AOT emits directly, at every
 * register-overlap signature its encoding allows (tools/vfpu_overlap_diff_gen.py), runs through
 * the generated body and sr_vfpu_interp from the same seeded state. About 30% of the lanes come
 * from an edge list (signed zeros, denormals, infinities, NaNs, FLT_MAX, saturation bounds,
 * large integers), the rest are small values or random bits, and the S, T and D prefixes are
 * drawn per state: identity, one prefix at a time, then all three; a state both lanes refuse runs
 * again with no prefix. Both lanes must leave the
 * GPRs, every v[] lane and vfpuCtrl[] identical. This is an AOT/interpreter cross-check, not PSP
 * evidence: where no hardware cell backs a form, its PSP result stays unmeasured. */
#ifndef SWEEP_STATES
#define SWEEP_STATES 48
#endif
#ifndef SWEEP_SEED
#define SWEEP_SEED 326u
#endif

static uint32_t sweep_next(uint32_t *x) {
    uint32_t v = *x;
    v ^= v << 13;
    v ^= v >> 17;
    v ^= v << 5;
    return *x = v;
}

static uint32_t sweep_lane(uint32_t *rng) {
    static const uint32_t edges[] = {
        0x00000000u, 0x80000000u,             /* +0, -0 */
        0x00000001u, 0x807fffffu, 0x007fffffu, /* smallest and largest denormals */
        0x00800000u, 0x80800000u,             /* FLT_MIN */
        0x7f800000u, 0xff800000u,             /* +inf, -inf */
        0x7fc00000u, 0xffc00000u, 0x7f800001u, 0xff812345u, 0x7fffffffu, /* NaNs */
        0x7f7fffffu, 0xff7fffffu,             /* FLT_MAX */
        0x3f800000u, 0xbf800000u, 0x3f7fffffu, 0x3f800001u, 0x3f000000u, /* saturation bounds */
        0x40490fdbu, 0x4b000000u, 0x4b800001u, /* pi, 2^23, 2^24 + 2 */
        0x4f000000u, 0xcf000000u, 0x4effffffu, /* 2^31, -2^31, just below 2^31 */
        0x477fff00u, 0x437f0000u,             /* 65535, 255 */
    };
    const uint32_t pick = sweep_next(rng) % 100u;
    if (pick < 30u) return edges[sweep_next(rng) % (uint32_t)(sizeof(edges) / sizeof(edges[0]))];
    if (pick < 65u) {
        const float f = (float)((int32_t)(sweep_next(rng) % 4001u) - 2000) / 64.0f;
        uint32_t bits;
        memcpy(&bits, &f, sizeof(bits));
        return bits;
    }
    return sweep_next(rng);
}

static void sweep_state(CpuState *s, uint32_t *rng, int k) {
    memset(s, 0, sizeof(*s));
    sr_vfpu_thread_ctrl_init(s);
    for (int i = 0; i < 128; i++) s->vi[i] = sweep_lane(rng);
    for (int i = 1; i < 32; i++) s->r[i] = sweep_next(rng);
    for (int i = 0; i < 32; i++) s->fi[i] = sweep_lane(rng);
    s->vfpuCtrl[3] = sweep_next(rng) & 0x3fu; /* VFPU_CC */
    /* S/T prefix: swizzle (8 bits), abs, constant and negate (4 bits each). D prefix:
     * saturation (2 bits per lane) and write mask (4 bits). */
    const int which = k % 8;
    if (which == 1 || which >= 4) s->vfpuCtrl[0] = sweep_next(rng) & 0xfffffu;
    if (which == 2 || which >= 4) s->vfpuCtrl[1] = sweep_next(rng) & 0xfffffu;
    if (which == 3 || which >= 4) s->vfpuCtrl[2] = sweep_next(rng) & 0xfffu;
}

static int sweep_diff(const CpuState *a, const CpuState *b, char *where, size_t n) {
    for (int i = 0; i < 32; i++)
        if (a->r[i] != b->r[i]) { snprintf(where, n, "r%d aot=0x%08x interp=0x%08x", i, a->r[i], b->r[i]); return 1; }
    for (int i = 0; i < 128; i++)
        if (a->vi[i] != b->vi[i]) { snprintf(where, n, "v%d aot=0x%08x interp=0x%08x", i, a->vi[i], b->vi[i]); return 1; }
    for (int i = 0; i < 16; i++)
        if (a->vfpuCtrl[i] != b->vfpuCtrl[i]) {
            snprintf(where, n, "vfpuCtrl[%d] aot=0x%08x interp=0x%08x", i, a->vfpuCtrl[i], b->vfpuCtrl[i]);
            return 1;
        }
    return 0;
}

/* PSP-3000 reads of the dot, cross, quaternion and matrix forms (PSP-VFPU-WIDEDOT-001,
 * 2026-11-08, issue #326, probe case vfpu-wide-dot-matrix: vdot.p/.q, vhdp.q, vcrsp.t, vqmul.q,
 * vtfm4.q, vhtfm4.q, vmmul.q at identity prefixes, plus vmmov, vrot and the constant fills).
 * wd_stream holds cells of that run, each the form index, the source words, then the result
 * words, the console's own values (synthetic operands, no game data). Selected: the cells
 * whose result is a NaN, an infinity or a negative zero first, then an even spread of the rest;
 * the run had 521 sum-of-products cells (549 with vmmov, vrot and the constant fills) and
 * sr_vfpu_dot_bits returned every sum. Every cell runs
 * through the AOT body (via the overlap-diff header) and sr_vfpu_interp. Image words are
 * m*16 + c*4 + r: vectors at the probe word's own registers, a matrix operand at matrix 1
 * (vmmul: vt at matrix 0 and vs at matrix 1), the destination at matrix 2. */
typedef struct { const char *name; int nsrc, ndst; } WdForm;
static const WdForm wd_forms[] = {
    {"vdot-p", 4, 1},  {"vdot-q", 8, 1},  {"vhdp-q", 8, 1},   {"vcrsp-t", 6, 3},  {"vqmul-q", 8, 4},
    {"vtfm-q", 20, 4}, {"vhtfm-q", 19, 4}, {"vmmul-q", 32, 16}, {"vmmul-qt", 32, 16},
    {"vmmov-q", 16, 16}, {"vrot-q", 1, 4}, {"vmzero-q", 0, 16}, {"vmidt-q", 0, 16},
    {"vmone-q", 0, 16},
};
static const uint32_t wd_stream[] = {
        0, 0x3fc00000u, 0xc0100000u, 0x3f400000u, 0x40800000u, 0xc0fc0000u,
        0, 0x7fc00011u, 0xc0100000u, 0x3f400000u, 0x40800000u, 0x7f800001u,
        0, 0xffc00022u, 0xc0100000u, 0x3f400000u, 0x40800000u, 0x7f800001u,
        0, 0x7f800033u, 0xc0100000u, 0x3f400000u, 0x40800000u, 0x7f800001u,
        0, 0x7f800000u, 0xc0100000u, 0x3f400000u, 0x40800000u, 0x7f800000u,
        0, 0x80000000u, 0xc0100000u, 0x3f400000u, 0x40800000u, 0xc1100000u,
        0, 0x3fc00000u, 0x80000000u, 0x3f400000u, 0x40800000u, 0x3f900000u,
        0, 0x3fc00000u, 0xc0100000u, 0x80000000u, 0x40800000u, 0xc1100000u,
        1, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0xc12d0000u,
        1, 0x7fc00011u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800001u,
        1, 0xffc00022u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800001u,
        1, 0x7f800033u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800001u,
        1, 0x7f800000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800000u,
        1, 0x3fc00000u, 0xc0100000u, 0xffc00022u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800001u,
        1, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x7f800000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800000u,
        1, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0x00000001u, 0x40200000u, 0xc0ca0000u,
        2, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0xc11e0000u,
        2, 0x7fc00011u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800001u,
        2, 0xffc00022u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800001u,
        2, 0x7f800033u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800001u,
        2, 0x7f800000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800000u,
        2, 0x3fc00000u, 0xc0100000u, 0xffc00022u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800001u,
        2, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x7f800000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800000u,
        2, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0x00000001u, 0x40200000u, 0xc0ac0000u,
        3, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f400000u, 0x40800000u, 0xbfc00000u,
      0xc10a0000u, 0x40900000u, 0x40f60000u,
        3, 0x7fc00011u, 0xc0100000u, 0x40400000u, 0x3f400000u, 0x40800000u, 0xbfc00000u,
      0xc10a0000u, 0x7f800001u, 0x7f800001u,
        3, 0xffc00022u, 0xc0100000u, 0x40400000u, 0x3f400000u, 0x40800000u, 0xbfc00000u,
      0xc10a0000u, 0x7f800001u, 0x7f800001u,
        3, 0x7f800033u, 0xc0100000u, 0x40400000u, 0x3f400000u, 0x40800000u, 0xbfc00000u,
      0xc10a0000u, 0x7f800001u, 0x7f800001u,
        3, 0x7f800000u, 0xc0100000u, 0x40400000u, 0x3f400000u, 0x40800000u, 0xbfc00000u,
      0xc10a0000u, 0x7f800000u, 0x7f800000u,
        3, 0x3fc00000u, 0x00000001u, 0x40400000u, 0x3f400000u, 0x40800000u, 0xbfc00000u,
      0xc1400000u, 0x40900000u, 0x40c00000u,
        3, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x7f800000u, 0x40800000u, 0xbfc00000u,
      0xc10a0000u, 0x7f800000u, 0x7f800000u,
        3, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f400000u, 0x40800000u, 0xffc00022u,
      0x7f800001u, 0x7f800001u, 0x40f60000u,
        4, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0xc08d0000u, 0x3fb00000u, 0x41640000u, 0x415f0000u,
        4, 0x7fc00011u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800001u, 0x7f800001u, 0x7f800001u, 0x7f800001u,
        4, 0xffc00022u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800001u, 0x7f800001u, 0x7f800001u, 0x7f800001u,
        4, 0x7f800033u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800001u, 0x7f800001u, 0x7f800001u, 0x7f800001u,
        4, 0x7f800000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0xff800000u,
        4, 0x3fc00000u, 0xc0100000u, 0xffc00022u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800001u, 0x7f800001u, 0x7f800001u, 0x7f800001u,
        4, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x7f800000u, 0x40800000u,
      0xbfc00000u, 0x40200000u, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0xff800000u,
        4, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f400000u, 0x40800000u,
      0x00000001u, 0x40200000u, 0xc0f90000u, 0xbf600000u, 0x41730000u, 0x41170000u,
        5, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f800000u, 0x40000000u,
      0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u,
      0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
      0xc13b0000u, 0xc13c0000u, 0x41670000u, 0x3f180000u,
        5, 0x7fc00011u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f800000u, 0x40000000u,
      0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u,
      0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
      0x7f800001u, 0x7f800001u, 0x7f800001u, 0x7f800001u,
        5, 0xffc00022u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f800000u, 0x40000000u,
      0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u,
      0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
      0x7f800001u, 0x7f800001u, 0x7f800001u, 0x7f800001u,
        5, 0x7f800033u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f800000u, 0x40000000u,
      0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u,
      0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
      0x7f800001u, 0x7f800001u, 0x7f800001u, 0x7f800001u,
        5, 0x7f800000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f800000u, 0x40000000u,
      0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u,
      0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
      0x7f800000u, 0xff800000u, 0x7f800000u, 0xff800000u,
        5, 0x3fc00000u, 0xc0100000u, 0xffc00022u, 0x3f200000u, 0x3f800000u, 0x40000000u,
      0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u,
      0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
      0x7f800001u, 0x7f800001u, 0x7f800001u, 0x7f800001u,
        5, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x7f800000u, 0x40000000u,
      0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u,
      0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
      0x7f800000u, 0xc13c0000u, 0x41670000u, 0x3f180000u,
        5, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f200000u, 0x3f800000u, 0x40000000u,
      0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u,
      0xbf400000u, 0x00000001u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
      0xc13b0000u, 0xc13c0000u, 0x412b0000u, 0x3f180000u,
        6, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f800000u, 0x40000000u, 0xc0400000u,
      0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u,
      0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0xc1380000u,
      0xc1480000u, 0x41858000u, 0x3e600000u,
        6, 0x7fc00011u, 0xc0100000u, 0x40400000u, 0x3f800000u, 0x40000000u, 0xc0400000u,
      0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u,
      0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x7f800001u,
      0x7f800001u, 0x7f800001u, 0x7f800001u,
        6, 0xffc00022u, 0xc0100000u, 0x40400000u, 0x3f800000u, 0x40000000u, 0xc0400000u,
      0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u,
      0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x7f800001u,
      0x7f800001u, 0x7f800001u, 0x7f800001u,
        6, 0x7f800033u, 0xc0100000u, 0x40400000u, 0x3f800000u, 0x40000000u, 0xc0400000u,
      0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u,
      0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x7f800001u,
      0x7f800001u, 0x7f800001u, 0x7f800001u,
        6, 0x7f800000u, 0xc0100000u, 0x40400000u, 0x3f800000u, 0x40000000u, 0xc0400000u,
      0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u,
      0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x7f800000u,
      0xff800000u, 0x7f800000u, 0xff800000u,
        6, 0x3fc00000u, 0x80000000u, 0x40400000u, 0x3f800000u, 0x40000000u, 0xc0400000u,
      0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u,
      0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0xc0e00000u,
      0xc0600000u, 0x41700000u, 0x3f000000u,
        6, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x80000000u, 0x40000000u, 0xc0400000u,
      0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u,
      0x3fa00000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0xc1500000u,
      0xc1480000u, 0x41858000u, 0x3e600000u,
        6, 0x3fc00000u, 0xc0100000u, 0x40400000u, 0x3f800000u, 0x40000000u, 0xc0400000u,
      0x3f000000u, 0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u,
      0x80000000u, 0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0xc1380000u,
      0xc1480000u, 0x414f0000u, 0x3e600000u,
        7, 0x3f000000u, 0x40600000u, 0x3e000000u, 0xc0400000u, 0xc0000000u, 0xc0900000u,
      0x40000000u, 0x3e800000u, 0x40c00000u, 0x3f800000u, 0x40800000u, 0x3fa00000u, 0xbf800000u,
      0xbfc00000u, 0xbf400000u, 0x40300000u, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x40b40000u, 0x419a4000u,
      0xc195c000u, 0x3fc40000u, 0xc1870000u, 0xc1700000u, 0x3ec00000u, 0x415b0000u, 0xc0580000u,
      0xc0d00000u, 0x42030000u, 0xc1890000u, 0xbec00000u, 0xc1230000u, 0x41530000u, 0xbf000000u,
        7, 0x3f000000u, 0x40600000u, 0x3e000000u, 0xc0400000u, 0xc0000000u, 0xc0900000u,
      0x40000000u, 0x3e800000u, 0x40c00000u, 0x3f800000u, 0x40800000u, 0x3fa00000u, 0xbf800000u,
      0xbfc00000u, 0xbf400000u, 0x40300000u, 0x7fc00011u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x7f800001u, 0x419a4000u,
      0xc195c000u, 0x3fc40000u, 0x7f800001u, 0xc1700000u, 0x3ec00000u, 0x415b0000u, 0x7f800001u,
      0xc0d00000u, 0x42030000u, 0xc1890000u, 0x7f800001u, 0xc1230000u, 0x41530000u, 0xbf000000u,
        7, 0x3f000000u, 0x40600000u, 0x3e000000u, 0xc0400000u, 0xc0000000u, 0xc0900000u,
      0x40000000u, 0x3e800000u, 0x40c00000u, 0x3f800000u, 0x40800000u, 0x3fa00000u, 0xbf800000u,
      0xbfc00000u, 0xbf400000u, 0x40300000u, 0xffc00022u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x7f800001u, 0x419a4000u,
      0xc195c000u, 0x3fc40000u, 0x7f800001u, 0xc1700000u, 0x3ec00000u, 0x415b0000u, 0x7f800001u,
      0xc0d00000u, 0x42030000u, 0xc1890000u, 0x7f800001u, 0xc1230000u, 0x41530000u, 0xbf000000u,
        7, 0x3f000000u, 0x40600000u, 0x3e000000u, 0xc0400000u, 0xc0000000u, 0xc0900000u,
      0x40000000u, 0x3e800000u, 0x40c00000u, 0x3f800000u, 0x40800000u, 0x3fa00000u, 0xbf800000u,
      0xbfc00000u, 0xbf400000u, 0x40300000u, 0x7f800033u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x7f800001u, 0x419a4000u,
      0xc195c000u, 0x3fc40000u, 0x7f800001u, 0xc1700000u, 0x3ec00000u, 0x415b0000u, 0x7f800001u,
      0xc0d00000u, 0x42030000u, 0xc1890000u, 0x7f800001u, 0xc1230000u, 0x41530000u, 0xbf000000u,
        7, 0x3f000000u, 0x40600000u, 0x3e000000u, 0xc0400000u, 0xc0000000u, 0xc0900000u,
      0x40000000u, 0x3e800000u, 0x40c00000u, 0x3f800000u, 0x40800000u, 0x3fa00000u, 0xbf800000u,
      0xbfc00000u, 0xbf400000u, 0x40300000u, 0x7f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x7f800000u, 0x419a4000u,
      0xc195c000u, 0x3fc40000u, 0xff800000u, 0xc1700000u, 0x3ec00000u, 0x415b0000u, 0x7f800000u,
      0xc0d00000u, 0x42030000u, 0xc1890000u, 0xff800000u, 0xc1230000u, 0x41530000u, 0xbf000000u,
        7, 0x3f000000u, 0x40600000u, 0x3e000000u, 0xc0400000u, 0xc0000000u, 0xc0900000u,
      0x40000000u, 0x3e800000u, 0x40c00000u, 0x3f800000u, 0x40800000u, 0x3fa00000u, 0xbf800000u,
      0xbfc00000u, 0xbf400000u, 0x40300000u, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0xffc00022u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x40b40000u, 0x419a4000u,
      0x7f800001u, 0x3fc40000u, 0xc1870000u, 0xc1700000u, 0x7f800001u, 0x415b0000u, 0xc0580000u,
      0xc0d00000u, 0x7f800001u, 0xc1890000u, 0xbec00000u, 0xc1230000u, 0x7f800001u, 0xbf000000u,
        7, 0x7f800000u, 0x40600000u, 0x3e000000u, 0xc0400000u, 0xc0000000u, 0xc0900000u,
      0x40000000u, 0x3e800000u, 0x40c00000u, 0x3f800000u, 0x40800000u, 0x3fa00000u, 0xbf800000u,
      0xbfc00000u, 0xbf400000u, 0x40300000u, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x7f800000u, 0xff800000u,
      0x7f800000u, 0xff800000u, 0xc1870000u, 0xc1700000u, 0x3ec00000u, 0x415b0000u, 0xc0580000u,
      0xc0d00000u, 0x42030000u, 0xc1890000u, 0xbec00000u, 0xc1230000u, 0x41530000u, 0xbf000000u,
        7, 0x3f000000u, 0x40600000u, 0x3e000000u, 0xc0400000u, 0xc0000000u, 0xc0900000u,
      0x40000000u, 0x3e800000u, 0x40c00000u, 0x3f800000u, 0x00000001u, 0x3fa00000u, 0xbf800000u,
      0xbfc00000u, 0xbf400000u, 0x40300000u, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x40b40000u, 0x419a4000u,
      0xc195c000u, 0x3fc40000u, 0xc1870000u, 0xc1700000u, 0x3ec00000u, 0x415b0000u, 0x410a0000u,
      0xc0f00000u, 0x41de0000u, 0xc1e10000u, 0xbec00000u, 0xc1230000u, 0x41530000u, 0xbf000000u,
        8, 0x3f000000u, 0x40600000u, 0x3e000000u, 0xc0400000u, 0xc0000000u, 0xc0900000u,
      0x40000000u, 0x3e800000u, 0x40c00000u, 0x3f800000u, 0x40800000u, 0x3fa00000u, 0xbf800000u,
      0xbfc00000u, 0xbf400000u, 0x40300000u, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u, 0x41130000u, 0x41688000u,
      0xc10b8000u, 0xc0400000u, 0x412a0000u, 0xc1bbc000u, 0x41010000u, 0x419e0000u, 0x414e0000u,
      0x41528000u, 0xc1150000u, 0x41be0000u, 0xc15c0000u, 0xc0e30000u, 0x41140000u, 0xc0980000u,
        9, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x40800000u,
      0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u,
      0x3e000000u, 0x40300000u, 0xbf800000u, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x40800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
        9, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x7fc00011u,
      0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u,
      0x3e000000u, 0x40300000u, 0xbf800000u, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x7fc00011u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
        9, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u, 0xbfc00000u, 0xffc00022u,
      0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u,
      0x3e000000u, 0x40300000u, 0xbf800000u, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0xffc00022u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
        9, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x7f800033u,
      0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u,
      0x3e000000u, 0x40300000u, 0xbf800000u, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x7f800033u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
        9, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x7f800000u,
      0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u,
      0x3e000000u, 0x40300000u, 0xbf800000u, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x7f800000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
        9, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x00000001u,
      0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u,
      0x3e000000u, 0x40300000u, 0xbf800000u, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x00000001u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
        9, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u, 0xbfc00000u, 0x80000000u,
      0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u, 0x40c00000u, 0xc0900000u,
      0x3e000000u, 0x40300000u, 0xbf800000u, 0x3f800000u, 0x40000000u, 0xc0400000u, 0x3f000000u,
      0xbfc00000u, 0x80000000u, 0x3e800000u, 0xc0000000u, 0x40600000u, 0xbf400000u, 0x3fa00000u,
      0x40c00000u, 0xc0900000u, 0x3e000000u, 0x40300000u, 0xbf800000u,
        10, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u,
        10, 0x80000000u, 0x3f800000u, 0x80000000u, 0x00000000u, 0x00000000u,
        10, 0x3f800000u, 0x80000000u, 0x3f800000u, 0x00000000u, 0x00000000u,
        10, 0x40800000u, 0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u,
        10, 0x7f800000u, 0x7f800001u, 0x7f800001u, 0x00000000u, 0x00000000u,
        10, 0xff800000u, 0x7f800001u, 0xff800001u, 0x00000000u, 0x00000000u,
        10, 0x7fc00011u, 0x7f800001u, 0x7f800001u, 0x00000000u, 0x00000000u,
        11, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
      0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
      0x00000000u, 0x00000000u, 0x00000000u,
        12, 0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x3f800000u,
      0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u,
      0x00000000u, 0x00000000u, 0x3f800000u,
        13, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u,
      0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u,
      0x3f800000u, 0x3f800000u, 0x3f800000u,
};

static void wd_place(CpuState *s, int f, uint32_t w, const uint32_t *src) {
    uint8_t ix[4];
    const int vs = (int)((w >> 8) & 0x7fu), vt = (int)((w >> 16) & 0x7fu);
    switch (f) {
    case 0: case 1: case 2: case 3: case 4: {
        const int n = f == 0 ? 2 : f == 3 ? 3 : 4;
        vreg_idx(vs, n, ix);
        for (int k = 0; k < n; k++) s->vi[ix[k]] = src[k];
        vreg_idx(vt, n, ix);
        for (int k = 0; k < n; k++) s->vi[ix[k]] = src[n + k];
        break;
    }
    case 5: case 6: {  /* vtfm / vhtfm: the vector at vt, the matrix at matrix 1 */
        const int n = f == 5 ? 4 : 3;
        vreg_idx(vt, n, ix);
        for (int k = 0; k < n; k++) s->vi[ix[k]] = src[k];
        for (int k = 0; k < 16; k++) s->vi[16 + k] = src[n + k];
        break;
    }
    case 7: case 8:
        for (int k = 0; k < 32; k++) s->vi[k] = src[k];
        break;
    case 9:
        for (int k = 0; k < 16; k++) s->vi[16 + k] = src[k];
        break;
    case 10:
        vreg_idx(vs, 1, ix);
        s->vi[ix[0]] = src[0];
        break;
    default:
        break;
    }
}

static int check_vmmul_pair_asymmetric(void) {
    const int c = find_overlap_diff_case("vmmul-p-asymmetric");
    CHECK(c >= 0, "vmmul.p is in the overlap-diff header");
    if (c < 0) return 1;

    CpuState aot, interp;
    setup_identity_compute(&aot);
    /* S columns (1,2), (3,4); T columns (5,7), (11,13). Slot 1 uses
     * S's second column, giving 3*5 + 4*7. */
    aot.v[16] = 1.0f; aot.v[17] = 2.0f;
    aot.v[20] = 3.0f; aot.v[21] = 4.0f;
    aot.v[32] = 5.0f; aot.v[33] = 7.0f;
    aot.v[36] = 11.0f; aot.v[37] = 13.0f;
    interp = aot;
    overlap_diff_run_codegen(&aot, c);
    const int kind = sr_vfpu_interp(&interp, overlap_diff_cases[c].w);
    CHECK(kind == SR_VFPU_COMPUTE, "vmmul.p interpreter executes");
    int bad = kind != SR_VFPU_COMPUTE;

    static const unsigned slots[] = {0, 1, 4, 5};
    static const uint32_t expected[] = {0x41980000u, 0x422c0000u, 0x42140000u, 0x42aa0000u};
    for (unsigned i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
        const unsigned slot = slots[i];
        const int ok = aot.vi[slot] == expected[i] && interp.vi[slot] == expected[i];
        CHECK(ok, "vmmul.p output word");
        if (!ok) {
            fprintf(stderr, "vmmul.p v[%u]: want 0x%08x aot=0x%08x interp=0x%08x\n",
                    slot, expected[i], aot.vi[slot], interp.vi[slot]);
            bad = 1;
        }
    }
    return bad;
}

static int check_vfpu_wide_dot_measured(void) {
    int bad = 0, reported = 0;
    const uint32_t *p = wd_stream, *end = wd_stream + sizeof(wd_stream) / sizeof(wd_stream[0]);
    while (p < end) {
        const int f = (int)p[0];
        const WdForm *form = &wd_forms[f];
        const uint32_t *src = p + 1, *want = src + form->nsrc;
        p = want + form->ndst;
        char name[32];
        snprintf(name, sizeof(name), "wide-%s", form->name);
        const int c = find_overlap_diff_case(name);
        CHECK(c >= 0, "wide-dot word is in the overlap-diff header");
        if (c < 0) { bad = 1; continue; }
        const uint32_t w = overlap_diff_cases[c].w;
        CpuState aot, interp;
        setup_identity_compute(&aot);
        for (int i = 0; i < 128; i++) aot.vi[i] = 0x7a5a5a00u + (uint32_t)i;
        wd_place(&aot, f, w, src);
        interp = aot;
        overlap_diff_run_codegen(&aot, c);
        const int kind = sr_vfpu_interp(&interp, w);
        uint8_t di[4];
        if (form->ndst <= 4) vreg_idx((int)(w & 0x7fu), form->ndst, di);
        int ok = kind == SR_VFPU_COMPUTE && memcmp(aot.vi, interp.vi, sizeof(aot.vi)) == 0;
        uint32_t ga = 0, gi = 0;
        int first = -1;
        for (int k = 0; k < form->ndst; k++) {
            const int at = form->ndst <= 4 ? di[k] : 32 + k;
            if (aot.vi[at] != want[k] || interp.vi[at] != want[k]) {
                if (first < 0) { first = k; ga = aot.vi[at]; gi = interp.vi[at]; }
                ok = 0;
            }
        }
        g_checks++;
        if (!ok) {
            g_failures++;
            bad = 1;
            if (reported++ < 12)
                fprintf(stderr, "FAIL: %s lane %d psp=0x%08x aot=0x%08x interp=0x%08x (src0=0x%08x)\n",
                        form->name, first, first >= 0 ? want[first] : 0u, ga, gi, form->nsrc ? src[0] : 0u);
        }
    }
    return bad;
}

/* Cells of the same run quoted by value, independent of wd_stream's selection: the sum of the
 * products is neither a float add chain nor an exact-then-rounded sum. (1, 2^-24,
 * 2^-24, 2^-24) . (1, 1, 1, 1) is 1 + 1.5 ulp and the console returned 1 + 1 ulp; (2^24, 1, 1, 1)
 * is 2^24 + 3 and it returned 2^24 + 2; 1e8 + 1 - 1e8 + 1 is zero in every operand order
 * because each product of 1 truncates away against the 1e8 term's exponent. The carry-out
 * cells separate that truncation of lower terms from the rounding to nearest even that follows
 * a carry into a higher binade, the rule PSP-VFPU-FUNNEL-001 measured for vfad. */
static int check_vfpu_wide_dot_quoted_cells(void) {
    static const struct { uint32_t a[4], b[4], want; const char *what; } dots[] = {
        {{0x3f800000u, 0x33800000u, 0x33800000u, 0x33800000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0x3f800001u, "1 + 3 * 2^-24 truncates to 1 + 1 ulp"},
        {{0x4b800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0x4b800001u, "2^24 + 3 truncates to 2^24 + 2"},
        {{0x4cbebc20u, 0x3f800000u, 0xccbebc20u, 0x3f800000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0x00000000u, "1e8 + 1 - 1e8 + 1 = 0"},
        {{0x3f800000u, 0xccbebc20u, 0x3f800000u, 0x4cbebc20u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0x00000000u, "the same terms in another order = 0"},
        /* Carry-out into the next binade rounds to nearest even (probe case vfpu-round-sep,
         * also PSP-VFPU-ROUNDSEP-001, PSP-3000, 2026-11-09, b = (1, 1, 1, 1) with the last lane of a
         * zero unless listed). */
        {{0x3f800003u, 0x3f800000u, 0x00000000u, 0x00000000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0x40000002u, "(1 + 3 ulp) + 1 rounds to nearest even at the carry-out"},
        {{0x3f800003u, 0x3f800003u, 0x3f800000u, 0x00000000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0x40400003u, "three terms carrying out into [2, 4)"},
        {{0x3f800001u, 0x3f800000u, 0x00000000u, 0x00000000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0x40000000u, "(1 + 1 ulp) + 1 = 2"},
        {{0xbf800003u, 0xbf800000u, 0x00000000u, 0x00000000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0xc0000002u, "(-1 - 3 ulp) - 1 rounds to nearest even"},
        {{0x3f800007u, 0x3f800000u, 0x00000000u, 0x00000000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0x40000004u, "(1 + 7 ulp) + 1 rounds up to 2 + 4 ulp"},
        {{0x3f800005u, 0x3f800000u, 0x00000000u, 0x00000000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0x40000002u, "(1 + 5 ulp) + 1 rounds down to 2 + 2 ulp"},
        {{0x40000001u, 0x40000000u, 0x00000000u, 0x00000000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0x40800000u, "(2 + 1 ulp) + 2 = 4"},
        {{0x7f800000u, 0x3f800000u, 0xff800000u, 0x3f800000u}, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0x7f800001u, "+Inf and -Inf terms give 0x7f800001"},
        {{0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x7f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u},
         0x7f800001u, "0 * Inf gives 0x7f800001"},
    };
    int bad = 0;
    const int c = find_overlap_diff_case("wide-vdot-q");
    CHECK(c >= 0, "wide-vdot-q word is in the overlap-diff header");
    if (c < 0) return 1;
    const uint32_t w = overlap_diff_cases[c].w;
    for (unsigned k = 0; k < sizeof(dots) / sizeof(dots[0]); k++) {
        uint8_t si[4], ti[4], di[1];
        CpuState aot, interp;
        setup_identity_compute(&aot);
        vreg_idx((int)((w >> 8) & 0x7fu), 4, si);
        vreg_idx((int)((w >> 16) & 0x7fu), 4, ti);
        vreg_idx((int)(w & 0x7fu), 1, di);
        for (int i = 0; i < 4; i++) {
            aot.vi[si[i]] = dots[k].a[i];
            aot.vi[ti[i]] = dots[k].b[i];
        }
        interp = aot;
        overlap_diff_run_codegen(&aot, c);
        const int kind = sr_vfpu_interp(&interp, w);
        g_checks++;
        if (kind != SR_VFPU_COMPUTE || aot.vi[di[0]] != dots[k].want || interp.vi[di[0]] != dots[k].want) {
            g_failures++;
            bad = 1;
            fprintf(stderr, "FAIL: vdot.q %s: psp=0x%08x aot=0x%08x interp=0x%08x\n", dots[k].what,
                    dots[k].want, aot.vi[di[0]], interp.vi[di[0]]);
        }
    }
    /* vcrsp.t: (1, 2^-24, 2^-24) x (1, 1, 1) = (0, 0xbf7ffffe, 0x3f7ffffe). */
    {
        const int cc = find_overlap_diff_case("wide-vcrsp-t");
        CHECK(cc >= 0, "wide-vcrsp-t word is in the overlap-diff header");
        if (cc < 0) return 1;
        const uint32_t wc = overlap_diff_cases[cc].w;
        static const uint32_t av[3] = {0x3f800000u, 0x33800000u, 0x33800000u};
        static const uint32_t bv[3] = {0x3f800000u, 0x3f800000u, 0x3f800000u};
        static const uint32_t want[3] = {0x00000000u, 0xbf7ffffeu, 0x3f7ffffeu};
        uint8_t si[3], ti[3], di[3];
        CpuState aot, interp;
        setup_identity_compute(&aot);
        vreg_idx((int)((wc >> 8) & 0x7fu), 3, si);
        vreg_idx((int)((wc >> 16) & 0x7fu), 3, ti);
        vreg_idx((int)(wc & 0x7fu), 3, di);
        for (int i = 0; i < 3; i++) {
            aot.vi[si[i]] = av[i];
            aot.vi[ti[i]] = bv[i];
        }
        interp = aot;
        overlap_diff_run_codegen(&aot, cc);
        const int kind = sr_vfpu_interp(&interp, wc);
        int ok = kind == SR_VFPU_COMPUTE;
        for (int i = 0; i < 3; i++) ok &= aot.vi[di[i]] == want[i] && interp.vi[di[i]] == want[i];
        g_checks++;
        if (!ok) {
            g_failures++;
            bad = 1;
            fprintf(stderr, "FAIL: vcrsp.t (1, 2^-24, 2^-24) x (1, 1, 1): aot=0x%08x 0x%08x 0x%08x\n",
                    aot.vi[di[0]], aot.vi[di[1]], aot.vi[di[2]]);
        }
    }
    return bad;
}

/* The sum-of-products adder in 32-bit integers (issue #3997) against the 64-bit version it
 * replaced, kept here verbatim (renamed) as the reference. The two must return the same word
 * for every operand set: directed edge cases (signed zeros, denormals, Inf, NaN, the overflow
 * and underflow edges, cancellation and every alignment distance with ties at each rounding
 * position) at each width 1-4, then a fixed-seed random sweep. The model reads no rounding or
 * flag state (it always rounds to nearest even, flushes denormal operands and gives the
 * canonical NaN), so the directed set also runs under every host rounding mode, which neither
 * version may follow. */
static uint32_t vdot_bits_64_reference(const uint32_t *a, const uint32_t *b, int n) {
    enum { GUARD = 2 };
    int32_t ex[4];
    uint64_t mt[4];
    int sg[4], inf_sign = -1, emax = 0;
    for (int i = 0; i < n; i++) {
        const uint32_t ae = (a[i] >> 23) & 0xffu, be = (b[i] >> 23) & 0xffu;
        sg[i] = (int)(((a[i] ^ b[i]) >> 31) & 1u);
        ex[i] = 0;
        mt[i] = 0;
        if (ae == 255u || be == 255u) {
            if ((ae == 255u && ((a[i] & 0x7fffffu) || be == 0u)) ||
                (be == 255u && ((b[i] & 0x7fffffu) || ae == 0u)))
                return 0x7f800001u;
            if (inf_sign >= 0 && inf_sign != sg[i]) return 0x7f800001u;
            inf_sign = sg[i];
            continue;
        }
        if (ae == 0u || be == 0u) continue;
        const uint64_t am = (uint64_t)((a[i] & 0x7fffffu) | 0x800000u) << GUARD;
        const uint64_t bm = (uint64_t)((b[i] & 0x7fffffu) | 0x800000u) << GUARD;
        mt[i] = (am * bm) >> (23 + GUARD);
        ex[i] = (int32_t)ae + (int32_t)be - 127;
    }
    if (inf_sign >= 0) return 0x7f800000u | ((uint32_t)inf_sign << 31);
    for (int i = 0; i < n; i++)
        if (mt[i] && ex[i] > emax) emax = ex[i];
    int64_t total = 0;
    for (int i = 0; i < n; i++) {
        const int d = emax - ex[i];
        const int64_t m = d >= 32 ? 0 : (int64_t)(mt[i] >> d);
        total += sg[i] ? -m : m;
    }
    uint32_t sign = 0u;
    if (total < 0) {
        sign = 0x80000000u;
        total = -total;
    }
    uint64_t mag = (uint64_t)total >> GUARD;
    if (mag == 0u || emax <= 0) return 0u;
    int width = 64 - __builtin_clzll(mag);
    if (width > 24) {
        const int sh = width - 24;
        const uint64_t half = 1ull << (sh - 1), low = mag & ((1ull << sh) - 1u);
        if (low > half || (low == half && ((mag >> sh) & 1u))) mag += half;
        width = 64 - __builtin_clzll(mag);
        mag >>= width - 24;
        emax += width - 24;
    } else {
        mag <<= 24 - width;
        emax -= 24 - width;
    }
    if (emax >= 255) return sign | 0x7f800000u;
    if (emax <= 0) return 0u;
    return sign | ((uint32_t)emax << 23) | ((uint32_t)mag & 0x7fffffu);
}

static unsigned long g_vdot32_cases, g_vdot32_bad;

static void vdot32_compare(const uint32_t *a, const uint32_t *b, int n, const char *set) {
    const uint32_t want = vdot_bits_64_reference(a, b, n), got = sr_vfpu_dot_bits(a, b, n);
    g_vdot32_cases++;
    if (got != want && g_vdot32_bad++ < 12) {
        fprintf(stderr, "FAIL: 32-bit dot %s n=%d a=", set, n);
        for (int i = 0; i < n; i++) fprintf(stderr, "%08x ", a[i]);
        fprintf(stderr, "b=");
        for (int i = 0; i < n; i++) fprintf(stderr, "%08x ", b[i]);
        fprintf(stderr, "64-bit=0x%08x 32-bit=0x%08x\n", want, got);
    }
}

static uint32_t vdot32_rng_state = 0x2545f491u;
static uint32_t vdot32_rng(void) {
    uint32_t x = vdot32_rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return vdot32_rng_state = x;
}

static void vdot32_directed(void) {
    static const uint32_t sp[] = {
        0x00000000u, 0x00000001u, 0x007fffffu, 0x00800000u, 0x00800001u, 0x00ffffffu, /* zero, denormals, min normals */
        0x1f800000u, 0x1fffffffu, 0x20000000u, 0x20000001u,                           /* product underflow edge */
        0x33800000u, 0x34000000u, 0x3f7fffffu, 0x3f800000u, 0x3f800001u, 0x3f800003u, /* 2^-24, 2^-23, around 1 */
        0x3fc00000u, 0x3fffffffu, 0x40000000u, 0x4b800000u, 0x4cbebc20u,               /* 1.5, 2, 2^24, 1e8 */
        0x5f000000u, 0x5f7fffffu, 0x5f800000u, 0x5f800001u,                           /* product overflow edge */
        0x7e800000u, 0x7f000000u, 0x7f7fffffu,                                        /* large, FLT_MAX */
        0x7f800000u, 0x7f800001u, 0x7fc00000u, 0x7fffffffu,                           /* Inf, NaNs */
    };
    enum { NSP = (int)(sizeof(sp) / sizeof(sp[0])) };
    const uint32_t one = 0x3f800000u;
    /* Every pair of specials, both signs, in one lane; the other lanes zero, one, the same
     * product negated (exact cancellation) or another special. */
    for (int n = 1; n <= 4; n++)
        for (int i = 0; i < NSP; i++)
            for (int j = 0; j < NSP; j++)
                for (uint32_t s = 0; s < 4; s++)
                    for (int fill = 0; fill < 4; fill++) {
                        uint32_t a[4], b[4];
                        a[0] = sp[i] | ((s & 1u) << 31);
                        b[0] = sp[j] | ((s & 2u) << 30);
                        for (int k = 1; k < 4; k++) {
                            switch (fill) {
                            case 0: a[k] = 0u; b[k] = 0u; break;
                            case 1: a[k] = one; b[k] = one | ((uint32_t)(k & 1) << 31); break;
                            case 2: a[k] = a[0] ^ 0x80000000u; b[k] = b[0]; break;
                            default:
                                a[k] = sp[(i + 7 * k) % NSP];
                                b[k] = sp[(j + 11 * k) % NSP] ^ ((uint32_t)k << 31);
                                break;
                            }
                        }
                        vdot32_compare(a, b, n, "special-pairs");
                    }
    /* Alignment and rounding: a term near 1 plus terms 2^-d smaller (d = 0..34), with mantissa
     * tails that land exactly on, below and above each rounding tie, added and subtracted. */
    static const uint32_t tails[] = {0u, 1u, 2u, 3u, 5u, 7u, 0x3fffffu, 0x400000u, 0x400001u, 0x7ffffeu, 0x7fffffu};
    enum { NT = (int)(sizeof(tails) / sizeof(tails[0])) };
    for (int n = 2; n <= 4; n++)
        for (int d = 0; d <= 34; d++)
            for (int t0 = 0; t0 < NT; t0++)
                for (int t1 = 0; t1 < NT; t1++)
                    for (uint32_t s = 0; s < 8; s++) {
                        uint32_t a[4], b[4];
                        const uint32_t e1 = (uint32_t)(127 - d);
                        a[0] = 0x3f800000u | tails[t0];
                        a[1] = ((s & 1u) << 31) | (e1 << 23) | tails[t1];
                        a[2] = ((s & 2u) << 30) | (e1 << 23) | tails[(t0 + t1) % NT];
                        a[3] = ((s & 4u) << 29) | ((uint32_t)(127 - d / 2) << 23) | tails[(t1 + 3) % NT];
                        for (int k = 0; k < 4; k++) b[k] = one;
                        vdot32_compare(a, b, n, "alignment");
                        /* The same sums with the scale moved into b, and near the exponent edges. */
                        uint32_t a2[4], b2[4];
                        for (int k = 0; k < 4; k++) {
                            a2[k] = (a[k] & 0x807fffffu) | 0x3f800000u;
                            b2[k] = (a[k] & 0x7f800000u) + ((s & 1u) ? 0x3e800000u : 0u);
                            const uint32_t ea = a[k] & 0x7f800000u;
                            if (s & 2u) b2[k] = ea - (ea > 0x3e800000u ? 0x3e000000u : 0u);
                        }
                        vdot32_compare(a2, b2, n, "alignment-scaled");
                    }
}

static int check_vfpu_dot_32bit_equivalence(void) {
    static const int host_modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
    const int saved_mode = fegetround();
    g_vdot32_cases = 0;
    g_vdot32_bad = 0;
    for (unsigned m = 0; m < sizeof(host_modes) / sizeof(host_modes[0]); m++) {
        CHECK(fesetround(host_modes[m]) == 0, "host rounding mode is available for the 32-bit dot check");
        vdot32_directed();
    }
    if (saved_mode != -1) (void)fesetround(saved_mode);
    const unsigned long directed = g_vdot32_cases;
    /* Random operands with a bias toward the interesting exponents: equal exponents
     * (cancellation), the underflow and overflow edges of a product, zero and 255. */
    vdot32_rng_state = 0x2545f491u;
    for (unsigned long k = 0; k < 1000000ul; k++) {
        const int n = 1 + (int)(k % 4u);
        const uint32_t base = 100u + vdot32_rng() % 56u;
        uint32_t a[4], b[4];
        for (int i = 0; i < n; i++) {
            uint32_t e[2];
            for (int h = 0; h < 2; h++) {
                const uint32_t r = vdot32_rng();
                switch (r % 12u) {
                case 0: e[h] = 0u; break;
                case 1: e[h] = 255u; break;
                case 2: e[h] = 1u + (r >> 8) % 4u; break;
                case 3: e[h] = 250u + (r >> 8) % 5u; break;
                case 4: e[h] = 60u + (r >> 8) % 10u; break;
                case 5: e[h] = 190u + (r >> 8) % 10u; break;
                case 6: case 7: e[h] = h ? 127u : base; break;
                case 8: e[h] = (h ? 127u : base) + (r >> 8) % 3u - 1u; break;
                default: e[h] = 100u + (r >> 8) % 56u; break;
                }
            }
            const uint32_t r = vdot32_rng(), r2 = vdot32_rng();
            static const uint32_t fixed_mant[] = {0u, 0x7fffffu, 1u, 0x400000u};
            const uint32_t ma = (r & 7u) < 4u ? fixed_mant[r & 3u] : (r2 & 0x7fffffu);
            const uint32_t mb = ((r >> 3) & 7u) < 4u ? fixed_mant[(r >> 3) & 3u] : (vdot32_rng() & 0x7fffffu);
            a[i] = (r & 0x80000000u) | (e[0] << 23) | ma;
            b[i] = ((r << 1) & 0x80000000u) | (e[1] << 23) | mb;
        }
        vdot32_compare(a, b, n, "random");
    }
    printf("32-bit dot equivalence: %lu directed (4 host rounding modes) + %lu random operand sets, "
           "seed 0x2545f491: %lu differ from the 64-bit reference\n",
           directed, g_vdot32_cases - directed, g_vdot32_bad);
    CHECK(g_vdot32_bad == 0,
          "sr_vfpu_dot_bits in 32-bit integers returns the 64-bit reference's word for every operand set");
    return g_vdot32_bad != 0;
}

/* vlog2's interpolation knots (src/rt/recomp.c sr_log2_approx, issue #326). sr_vfpu_log2's
 * upper knot (i+64)&~63 reaches the end point 0x800000 for mantissas from 0x7FFFC0 up, FLT_MAX
 * among them, where the old code also read the entry after the 129-entry table and the entry
 * after the 128-entry quadratic one. Both carry zero weight there, so only the ASan/UBSan build
 * (and the alias-edge sweep's FLT_MAX lanes in it) saw the fault; this pins the knot value. */
static int check_log2_top_knot(void) {
    int bad = 0;
    for (uint32_t k = 0; k <= 128u; k++)
        if (sr_log2_approx(k << 16) != sr_log2_lut65536[k]) {
            fprintf(stderr, "FAIL: sr_log2_approx(0x%06x) != knot entry %u\n", k << 16, k);
            bad = 1;
        }
    for (uint32_t e = 0x3f800000u; e <= 0x7f000000u; e += 0x3f800000u) {
        float prev = -INFINITY;
        for (uint32_t m = 0x7fff80u; m <= 0x7fffffu; m++) {
            const uint32_t bits = e | m;
            float x, r;
            memcpy(&x, &bits, 4);
            r = sr_vfpu_log2(x);
            const float hi = (float)((int32_t)(e >> 23) - 126);
            if (!(r >= prev && r <= hi)) {
                fprintf(stderr, "FAIL: vlog2(0x%08x) = %a, not in [%a, %a]\n", bits, r, prev, hi);
                bad = 1;
            }
            prev = r;
        }
    }
    CHECK(!bad, "vlog2 knots: the end point 0x800000 is the last table entry; vlog2 rises to the next binade");
    return bad;
}

/* One sweep state through one AOT body (the production one, or the mutant) and the
 * interpreter. Returns 1 and fills where[] when the two lanes disagree. */
static int sweep_one(int c, int mutant, CpuState *s0, char *where, size_t n) {
    const uint32_t w = sweep_cases[c].w;
    CpuState aot = *s0, interp = *s0;
    if (mutant >= 0) sweep_run_mutant(&aot, mutant);
    else sweep_run_codegen(&aot, c);
    const int kind = sr_vfpu_interp(&interp, w);
    const int interp_stopped = kind != SR_VFPU_COMPUTE && kind != SR_VFPU_STATE;
    if (interp_stopped != sweep_stopped) {
        snprintf(where, n, "interpreter %s, generated code %s",
                 interp_stopped ? "refused" : "computed", sweep_stopped ? "stopped" : "computed");
        return 1;
    }
    /* A stop in both lanes must leave the state untouched (pc is not compared). */
    return sweep_diff(&aot, &interp, where, n) || (interp_stopped && sweep_diff(&aot, s0, where, n));
}

static int check_alias_edge_sweep(void) {
    static int form_bad[SWEEP_NFORMS];
    int bad_cases = 0, stopped = 0, reported = 0;
    uint32_t rng = SWEEP_SEED;
    for (int c = 0; c < SWEEP_NCASES; c++) {
        int case_bad = 0;
        for (int k = 0; k < SWEEP_STATES && !case_bad; k++) {
            CpuState s0;
            char where[96];
            sweep_state(&s0, &rng, k);
            case_bad = sweep_one(c, -1, &s0, where, sizeof(where));
            if (!case_bad && sweep_stopped) {
                /* A prefix without a recorded rule: compare the same lanes with none pending. */
                stopped++;
                s0.vfpuCtrl[0] = s0.vfpuCtrl[1] = 0xe4u;
                s0.vfpuCtrl[2] = 0u;
                case_bad = sweep_one(c, -1, &s0, where, sizeof(where));
            }
            if (case_bad && !form_bad[sweep_cases[c].form] && reported++ < 60)
                fprintf(stderr, "MISMATCH alias-edge sweep %s op=0x%08x %s state=%d S=0x%05x T=0x%05x D=0x%03x: %s\n",
                        sweep_forms[sweep_cases[c].form], sweep_cases[c].w, sweep_cases[c].alias, k,
                        s0.vfpuCtrl[0], s0.vfpuCtrl[1], s0.vfpuCtrl[2], where);
        }
        if (case_bad) {
            bad_cases++;
            form_bad[sweep_cases[c].form] = 1;
        }
    }
    int bad_forms = 0;
    for (int f = 0; f < SWEEP_NFORMS; f++) bad_forms += form_bad[f];
    printf("alias-edge sweep: %d forms, %d instances, %d states each, seed %u: %d instances "
           "(%d forms) differ; %d states stopped fail-closed in both lanes\n",
           SWEEP_NFORMS, SWEEP_NCASES, SWEEP_STATES, SWEEP_SEED, bad_cases, bad_forms, stopped);
    CHECK(bad_cases == 0, "alias-edge sweep: AOT codegen and sr_vfpu_interp agree on every form, alias and state");

    /* The mutant (vadd run twice, sources re-read after the destination is written) must
     * mismatch on exactly the instances whose destination overlaps a source. */
    int mutant_wrong = 0, mutant_hits = 0;
    for (int m = 0; m < SWEEP_NMUTANTS; m++) {
        const int c = sweep_mutant_case[m];
        const char *alias = sweep_cases[c].alias;
        const int expect = strstr(alias, "d=s") || strstr(alias, "d~s") ||
                           strstr(alias, "d=t") || strstr(alias, "d~t");
        uint32_t mrng = SWEEP_SEED ^ (uint32_t)c;
        int hit = 0;
        for (int k = 0; k < SWEEP_STATES && !hit; k++) {
            CpuState s0;
            char where[96];
            sweep_state(&s0, &mrng, k);
            hit = sweep_one(c, m, &s0, where, sizeof(where));
        }
        mutant_hits += hit;
        if (hit != expect) {
            mutant_wrong++;
            fprintf(stderr, "alias-edge sweep mutant: %s op=0x%08x %s %s\n", sweep_forms[sweep_cases[c].form],
                    sweep_cases[c].w, alias, hit ? "mismatched without an overlap" : "was not caught");
        }
    }
    printf("alias-edge sweep mutant: %d vadd instances, %d mismatch, all of them the overlapping ones: %s\n",
           SWEEP_NMUTANTS, mutant_hits, mutant_wrong == 0 ? "PASS" : "FAIL");
    CHECK(mutant_wrong == 0 && mutant_hits > 0, "alias-edge sweep mutant: exactly the aliased vadd instances mismatch");
    return bad_cases != 0 || mutant_wrong != 0 || mutant_hits == 0;
}

int main(void) {
    int bad = 0;
    bad |= check_psp_measured_vfpu9();
    bad |= check_psp_measured_funnel();
    bad |= check_psp_measured_sort();
    bad |= check_psp_measured_forms2();
    bad |= check_vus2i_vs2i_measured_words();
    bad |= check_vus2i_t_measured();
    bad |= check_vfpu_basic_arith_measured();
    bad |= check_vfpu_unary_arith_measured();
    bad |= check_vfpu_dprefix_saturation_signed_zero();
    bad |= check_vmscl_measured();
    bad |= check_vocp_vcrs_measured();
    bad |= check_vfim_measured();
    bad |= check_vrndi_rule_cells();
    bad |= check_mtvc_control_write_masks();
    bad |= check_vfpu_forms_measured();
    bad |= check_pspautotests_vdet();
    bad |= check_pspautotests_vsbn();
    bad |= check_pspautotests_vt5551_vt5650();
    bad |= check_pspautotests_byte_unpack_sizes();
    bad |= check_pspautotests_prefixes();
    bad |= check_vfpu_prefix_forms_measured();
    bad |= check_vfpu_prefix_rest_measured();
    bad |= check_vfpu_overlap_measured();
    bad |= check_vfpu_overlap_cells_measured();
    bad |= check_cop2_control_transfers();
    bad |= check_vfpu_cc_write_mask();
    bad |= check_vcmp_denormal_operands();
    bad |= check_vcmp_special_operands();
    bad |= check_quad_memops();
    bad |= check_generated_vfpu_memory();
    bad |= check_census_boundaries();
    bad |= check_prefix_rest();
    bad |= check_generated_svq_alignment();
    bad |= check_quad_wb_measured();
    bad |= check_vcrs_widths();
    bad |= check_vasin_measured_domain_words();
    bad |= check_vfpu_compare_measured_words();
    bad |= check_vscmp_hle_issues_cells();
    bad |= check_vrexp2_measured_words();
    bad |= check_vcmov_condition_seven();
    bad |= check_vfpu3_compare_forms();
    bad |= check_mfvc_zero_is_noop();
    bad |= check_vrot_overlap();
    bad |= check_vhdp_vmscl_overlap();
    bad |= check_overlap_diff();
    bad |= check_integer_pack_generated();
    bad |= check_vfpu3_compare_parity();
    bad |= check_vhdp_signed_zero_corpus();
    bad |= check_vf2i_conversions();
    bad |= check_vf2i_measured_cells();
    bad |= check_vi2f_scales();
    bad |= check_vfpu_wide_dot_measured();
    bad |= check_vmmul_pair_asymmetric();
    bad |= check_vfpu_wide_dot_quoted_cells();
    bad |= check_vfpu_dot_32bit_equivalence();
    bad |= check_log2_top_knot();
    bad |= check_alias_edge_sweep();
    bad |= g_failures != 0;
    if (bad == 0) {
        printf("vfpu_interp_selftest: all %d checks passed\n", g_checks);
        return 0;
    }
    fprintf(stderr, "vfpu_interp_selftest: %d/%d checks FAILED\n", g_failures, g_checks);
    return 1;
}
