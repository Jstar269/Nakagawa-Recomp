// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors
//
/*
 * in callable form, used to verify the VFPU against reference trace data and as the
 * interpreter fallback (ARCHITECTURE.md section 3). Reuses the runtime prefix/transcendental
 * kernels in recomp.c.
 *
 * sr_vfpu_interp executes one VFPU compute or prefix instruction against the CpuState and
 * returns SR_VFPU_COMPUTE (a value-producing op, compare v[]/f[] against the oracle),
 * SR_VFPU_STATE (a prefix/control or store op), SR_VFPU_OTHER (not handled here), or
 * SR_VFPU_ACCESS_REFUSED (a load or store whose guest span is out of range); the codes
 * are recomp.h's.
 */

#include "recomp.h"

#include <math.h>
#include <string.h>

/* SR_NAN_TRAP (issue #69): report a VFPU result that went non-finite from
 * all-finite operands, so the instruction that ORIGINATED a NaN is named rather
 * than every later instruction that echoed it. `s->pc` is the architectural PC
 * the AOT fallback sets before calling here; `vd` is the guest destination
 * register number in scope at each site. With the option off the macro is
 * ((void)0) and no argument -- including the lane arrays -- is evaluated.
 *
 * Covered: every value-producing VFPU lane form whose operands are already
 * materialised in a local array. Not covered, deliberately: the pure bit
 * reinterpretations (vs2i/vi2uc/vi2c/vi2us/vi2s/vf2i*, which write integer
 * words into v[]), vi2f (a signed 32-bit integer always widens to a finite
 * float32), viim/vfim/vcst/vzero/vone/vidt/vmidt/vmzero/vmone (constant
 * broadcasts, which have no input to be non-finite relative to), lv/sv memory
 * forms (guest data, not a computed result), and the raw per-element v[]
 * element writes of the VFPUMatrix1 row copies (vmmov/vmscl rows), which move
 * an existing lane rather than compute one. */
#ifdef SR_NAN_TRAP
#define VFPU_NAN(OP, OUT, NOUT, A, NA, B, NB) \
    SR_NAN_TRAP_V2(s->pc, (OP), (uint32_t)(vd), (OUT), (NOUT), (A), (NA), (B), (NB))
/* One-source forms use the one-source trap, exactly as the generated code does. */
#define VFPU_NAN1(OP, OUT, NOUT, A, NA) \
    SR_NAN_TRAP_V(s->pc, (OP), (uint32_t)(vd), (OUT), (NOUT), (A), (NA))
#else
#define VFPU_NAN(OP, OUT, NOUT, A, NA, B, NB) ((void)0)
#define VFPU_NAN1(OP, OUT, NOUT, A, NA) ((void)0)
#endif

/* Physical v[] indices for a VFPU vector register; the C twin of
 * tools/codegen.py vreg_indices().
 *
 * Origin: written from PPSSPP's voffset-integrated addressing
 * (MIPSVFPUUtils.cpp). That lineage is real and is retained.
 *
 * Authority: measured on a PSP-3001 (6.61-ARK, 2/2 reproducible runs) under
 * HQ-1. All 128 scalar encodings and 14 selected wide encodings matched,
 * including the two discriminating cases -- triple width takes its row from
 * bit 6 alone, and transpose wraps as (row + lane) & 3 rather than saturating.
 * See tests/fixtures/vfpu_addressing/hardware_vfpu_addr_001.json and issue #296.
 *
 * Boundary: 14 of 512 wide encodings were observed on silicon. The remainder
 * are covered only by derived cross-implementation tests
 * (tests/native/vfpu_addr_selftest.c driven by tools/test_vfpu_addressing.py), which
 * assert that this decoder and the Python one agree over the whole finite
 * domain. That is a consistency property, not a hardware measurement.
 *
 * mreg_idx() below was NOT probed and still rests on PPSSPP alone. */
static int vreg_idx(int reg, int size, uint8_t *out) {
    int mtx = (reg >> 2) & 7, col = reg & 3, transpose = (reg >> 5) & 1, row, length;
    if (size == 1) { transpose = 0; row = (reg >> 5) & 3; length = 1; }
    else if (size == 2) { row = (reg >> 5) & 2; length = 2; }
    else if (size == 3) { row = (reg >> 6) & 1; length = 3; }
    else { row = (reg >> 5) & 2; length = 4; }
    for (int i = 0; i < length; i++)
        out[i] = transpose ? (uint8_t)(mtx * 16 + ((row + i) & 3) * 4 + col)
                           : (uint8_t)(mtx * 16 + col * 4 + ((row + i) & 3));
    return length;
}

static int mreg_idx(int reg, int side, int j, int i) {
    int mtx = (reg >> 2) & 7, col = reg & 3, transpose = (reg >> 5) & 1, row;
    if (side == 1) { transpose = 0; row = (reg >> 5) & 3; }
    else if (side == 3) row = (reg >> 6) & 1;
    else row = (reg >> 5) & 2;
    return transpose ? mtx * 16 + ((row + i) & 3) * 4 + ((col + j) & 3)
                     : mtx * 16 + ((col + j) & 3) * 4 + ((row + i) & 3);
}

static int vsize(uint32_t w) { return (((w >> 7) & 1) | ((w >> 14) & 2)) + 1; }

static void eat_prefix(CpuState *s) {
    s->vfpuCtrl[0] = 0xe4u;
    s->vfpuCtrl[1] = 0xe4u;
    s->vfpuCtrl[2] = 0u;
}

/* Arithmetic conventions measured on a PSP-3000 for vsgn, vbfy1 and vbfy2
 * (2026-10-24, issue #326; vectors in vfpu_interp_selftest.c check_psp_measured_vfpu9):
 * a denormal operand counts as a zero of the same sign, and a NaN result
 * (inf - inf, or a NaN operand) is written as the canonical 0x7f800001 -- neither
 * the operand payload nor the host default NaN survives. Flushing a denormal
 * RESULT is applied for symmetry but no measured cell produced one. */
static uint32_t vfpu_daz(uint32_t b) {
    return (b & 0x7f800000u) == 0u ? (b & 0x80000000u) : b;
}

/* A raw word's sign-magnitude order key: vscmp and vsrt order lanes by it. */
static int64_t vfpu_sm_key(uint32_t b) {
    return (b >> 31) ? -(int64_t)(b & 0x7fffffffu) : (int64_t)(b & 0x7fffffffu);
}

/* One vscmp lane: -1.0, 0.0 or +1.0 for a < b, a == b, a > b, in sign-magnitude integer
 * order of the raw words after vfpu_daz flushes a denormal to a zero of its sign. Unlike
 * vsge/vslt, a NaN is not unordered: a NaN with a clear sign bit is above +infinity and
 * every non-NaN value, one with a set sign bit below -infinity, and two NaNs order by
 * payload; +0 and -0 are equal. Measured on a PSP-3000: PSP-VFPU-CMP-001 (2026-10-15, a
 * quiet or signalling NaN against 1.5 on either side, signed zeros, infinities) and
 * PSP-HLE-ISSUES-001 (2026-10-24, captured, not acceptance-eligible: NaN against NaN and
 * against infinity, denormal against zero, at every width). The generated code
 * (tools/codegen.py, VFPU3 sub-op 5) emits the same lane. */
static float vscmp_lane(float a, float b) {
    uint32_t ab, bb;
    memcpy(&ab, &a, 4);
    memcpy(&bb, &b, 4);
    const int64_t ka = vfpu_sm_key(vfpu_daz(ab));
    const int64_t kb = vfpu_sm_key(vfpu_daz(bb));
    return ka < kb ? -1.0f : (ka > kb ? 1.0f : 0.0f);
}

static uint32_t vfpu_add_bits(uint32_t a, uint32_t b) {
    float fa, fb, fr;
    uint32_t r;
    a = vfpu_daz(a);
    b = vfpu_daz(b);
    memcpy(&fa, &a, 4);
    memcpy(&fb, &b, 4);
    fr = fa + fb;
    memcpy(&r, &fr, 4);
    if ((r & 0x7fffffffu) > 0x7f800000u) return 0x7f800001u;
    return vfpu_daz(r);
}

/* Write raw result words through the D prefix: saturation clamps a non-NaN lane, then the
 * write mask applies. Raw words keep the canonical NaN bit-exact where a float store might
 * quiet it. pspautotests 49ed32cd prefix_consume.expected and prefix_unpack.expected (recorded
 * on a PSP) show the saturation reading the integer results of vf2h, vc2i, vuc2i and vus2i as
 * floats. */
static void vwrite_bits(CpuState *s, const uint8_t *di, uint32_t *d, int n, uint32_t dprefix) {
    for (int i = 0; i < n; i++) {
        int sat = (dprefix >> (i * 2)) & 3;
        if ((sat == 1 || sat == 3) && (d[i] & 0x7fffffffu) <= 0x7f800000u) {
            float f, lo = sat == 1 ? 0.0f : -1.0f;
            memcpy(&f, &d[i], 4);
            f = f >= 1.0f ? 1.0f : (f <= lo ? lo : f); /* [0:1] writes +0 for -0 (PSP-VFPU-PREFIX-001) */
            memcpy(&d[i], &f, 4);
        }
        if (!((dprefix >> (8 + i)) & 1u)) s->vi[di[i]] = d[i];
    }
}

/* vt4444 lane packing: the high nibble of each byte, in byte order. */
static uint32_t vt4444_pack(uint32_t x) {
    return ((x >> 4) & 0xfu) | (((x >> 12) & 0xfu) << 4)
         | (((x >> 20) & 0xfu) << 8) | (((x >> 28) & 0xfu) << 12);
}

/* vt5551 and vt5650 lane packing: the top 5 bits of bytes 0 and 2 and the top 5 (5551) or 6
 * (5650) bits of byte 1, low byte lowest; 5551 adds the top bit of byte 3 as bit 15. */
static uint32_t vt5551_pack(uint32_t x) {
    return ((x >> 3) & 0x1fu) | (((x >> 11) & 0x1fu) << 5)
         | (((x >> 19) & 0x1fu) << 10) | (((x >> 31) & 1u) << 15);
}

static uint32_t vt5650_pack(uint32_t x) {
    return ((x >> 3) & 0x1fu) | (((x >> 10) & 0x3fu) << 5) | (((x >> 19) & 0x1fu) << 11);
}

/* vcst constant table, computed with the same float expressions as PPSSPP (MIPS.cpp).
 * Literal PSP/PPSSPP float32 results: host libm and extended precision must not change
 * vcst bit patterns across compilers. */
static const uint32_t sr_cst_bits[32] = {
    0x00000000,0x7f7fffff,0x3fb504f3,0x3f3504f3,0x3f906eba,0x3f22f983,0x3ea2f983,0x3f490fdb,
    0x3fc90fdb,0x40490fdb,0x402df854,0x3fb8aa3b,0x3ede5bd9,0x3f317218,0x40135d8e,0x40c90fdb,
    0x3f060a92,0x3e9a209b,0x40549a78,0x3f5db3d7,0,0,0,0,0,0,0,0,0,0,0,0,
};

/* Whether vmmov, or vmscl by scalar_reg (-1: none), with a prefix is one PSP-VFPU-PREFIX-002 and -003 record: a
 * destination that holds neither a lane of the source nor the scalar, from .p on (no assembler writes .s). The order
 * of the writes in the other case is unknown. */
static int vfpu_matrix_prefix_recorded(int vd, int vs, int scalar_reg, int side) {
    uint8_t sc[1] = {0xffu}; /* no lane */
    if (side < 2) return 0;
    if (scalar_reg >= 0) vreg_idx(scalar_reg, 1, sc);
    for (int d = 0; d < side * side; d++) {
        const uint8_t at = (uint8_t)mreg_idx(vd, side, d / side, d % side);
        if (at == sc[0]) return 0;
        for (int k = 0; k < side * side; k++)
            if (at == (uint8_t)mreg_idx(vs, side, k / side, k % side)) return 0;
    }
    return 1;
}

/* The first constant that sr_vfpu_scalar_read (recomp.h) takes by a scalar's row other than 0. */
void sr_vfpu_scalar_row_note(void) {
    static int s_logged;
    if (s_logged) return;
    s_logged = 1;
    fprintf(stderr, "VFPU: PPSSPP-derived, not PSP-measured: a constant in the T prefix of vscl or vmscl is chosen "
                    "by the scalar's row\n");
}

/* vmscl: matrix * scalar (op 0x3c sub 4, and its VFPUMatrix1 alias). A prefix reaches only the last
 * column, which then is a vscl of its own (PSP-VFPU-PREFIX-002, .q; -003, .p and .t; pspautotests 49ed32cd
 * prefix_consume.expected shows C000 as with no prefix). The final row reads the scalar again, after the
 * earlier rows are written. `vd` is named so VFPU_NAN reports the destination. Each caller keeps its own return, so the VFPU census
 * (tools/vfpu_coverage_report.py) still tells the two encodings apart by return site. */
static void vfpu_vmscl(CpuState *s, int vd, int vs, int scalar_reg, int side) {
    uint8_t sc[1], src[4], dst[4], scv[4];
    float row[4], t[4], d[4];
    vreg_idx(scalar_reg, 1, sc);
    float scalar = s->v[sc[0]];
    if (!sr_vfpu_pfx_none(s)) {
        const int k = side - 1;
        for (int i = 0; i < side; i++) {
            src[i] = (uint8_t)mreg_idx(vs, side, k, i);
            dst[i] = (uint8_t)mreg_idx(vd, side, k, i);
        }
        sr_vread(row, s, src, side, s->vfpuCtrl[0]);
        sr_vfpu_scalar_read(t, s, sc[0], side, s->vfpuCtrl[1]);
        for (int i = 0; i < side; i++) d[i] = sr_vfpu_mul(row[i], t[i]);
        sr_vfpu_zero_outside(d, side, s->vfpuCtrl[0], SR_VFPU_PFX_ID);
        for (int j = 0; j < k; j++)
            for (int i = 0; i < side; i++)
                s->v[mreg_idx(vd, side, j, i)] = sr_vfpu_mul(s->v[mreg_idx(vs, side, j, i)], scalar);
        VFPU_NAN("vmscl", d, side, row, side, t, side);
        sr_vwrite(s, dst, d, side, s->vfpuCtrl[2]);
        return;
    }
    for (int i = 0; i < side - 1; i++)
        for (int j = 0; j < side; j++)
            s->v[mreg_idx(vd, side, j, i)] = sr_vfpu_mul(s->v[mreg_idx(vs, side, j, i)], scalar);
    for (int j = 0; j < side; j++) {
        src[j] = (uint8_t)mreg_idx(vs, side, j, side - 1);
        dst[j] = (uint8_t)mreg_idx(vd, side, j, side - 1);
        scv[j] = sc[0];
    }
    sr_vread(row, s, src, side, SR_VFPU_PFX_ID);
    sr_vread(t, s, scv, side, SR_VFPU_PFX_ID);
    for (int j = 0; j < side; j++) d[j] = sr_vfpu_mul(row[j], t[j]);
    VFPU_NAN("vmscl", d, side, row, side, t, side);
    sr_vwrite(s, dst, d, side, 0u);
}

int sr_vfpu_interp(CpuState *s, uint32_t w) {
    uint32_t op = w >> 26;

    /* COP2 register transfers (issue G-25): mfv/mfvc (sub 3) and mtv/mtvc
     * (sub 7) are the differential oracle for the op-0x12 codegen emitter.
     * The seven-bit VFPU register number uses the same scalar physical-register
     * mapping as codegen.vreg_indices(); 128..143 address vfpuCtrl[0..15].
     * Reject the remaining control-register numbers before touching state. */
    if (op == 0x12) {
        int sub = (w >> 21) & 0x1F;
        int rt = (w >> 16) & 0x1F;
        int imm = w & 0xFF;
        uint8_t vi_idx[1];
        if (sub != 3 && sub != 7) return SR_VFPU_OTHER;
        /* mfv/mfvc into $zero has no architectural effect: MIPS discards every write to r0,
         * whatever register is read. Compilers emit `mfvc $zero, 255` (0x486000ff) as a VFPU
         * pipeline-sync idiom, so it must complete as a no-op rather than fail closed (#326). */
        if (sub == 3 && rt == 0) return SR_VFPU_COMPUTE;
        if (imm >= 144) return SR_VFPU_OTHER;
        if (sub == 3) {           /* mfv / mfvc: VFPU -> GPR */
            if (imm < 128) {
                vreg_idx(imm, 1, vi_idx);
                s->r[rt] = s->vi[vi_idx[0]];
            } else s->r[rt] = s->vfpuCtrl[imm - 128];
            return SR_VFPU_COMPUTE;
        }
        if (sub == 7) {           /* mtv / mtvc: GPR -> VFPU */
            uint32_t value = rt == 0 ? 0u : s->r[rt];
            if (imm < 128) {
                vreg_idx(imm, 1, vi_idx);
                s->vi[vi_idx[0]] = value;
                return SR_VFPU_COMPUTE;
            }
            const int ctrl = imm - 128;
            if (ctrl <= 1) {
                /* The S/T prefixes keep bits 0..19 and D bits 0..11 (pspautotests e37443a6
                 * tests/cpu/vfpu/prefix_ctrl.expected, recorded on a PSP: 0xffffffff reads
                 * back 000fffff, 000fffff, 00000fff; 0xffffff00 to D reads 00000f00). */
                value &= 0xfffffu;
            } else if (ctrl == 2) {
                value &= 0xfffu;
            } else if (ctrl == 3) {
                /* VFPU_CC keeps only bits 0..5 (unrecorded PSP read, PSP-3000, 2026-11-08,
                 * issue #326, probe case vfpu-cc-cmov: mtvc then mfvc read back written & 0x3f
                 * in every cell). */
                value &= 0x3fu;
            } else if (ctrl >= 8) {
                /* RCX0-7 keep bits 0..19 and read 0x3f8 above them (pspautotests e37443a6
                 * tests/cpu/vfpu/vrnd.expected, recorded on a PSP: 00000001 reads 3f800001,
                 * ffffffff reads 3f8fffff, 12345678 reads 3f845678). */
                value = (value & 0xfffffu) | 0x3f800000u;
            }
            /* Controls 4-7 have no recorded write and keep the word as written. */
            s->vfpuCtrl[ctrl] = value;
            return SR_VFPU_COMPUTE;
        }
    }

    /* VFPU memory operations, including the left/right quad merge instructions used
     * by ulv.q/usv.q.  Address low bits 0/1 belong to the encoding; effective offsets
     * are therefore sign-extended after masking with 0xFFFC. */
    if (op == 0x32 || op == 0x3a) {  /* lv.s / sv.s */
        int vt=((w>>16)&0x1F)|((w&3)<<5), base=(w>>21)&0x1F;
        uint32_t addr=s->r[base]+(uint32_t)(int32_t)(int16_t)(w&0xFFFCu);
        /* MEASURED (PSP-A3-08 and PSP-A3-12): singles need 4-byte alignment.
         * Under --lle-cpu the same width-relative check as scalar loads/stores
         * runs before the access, so a fault leaves the destination and guest
         * memory untouched. No single-alignment cell remains synthetic. */
        if (sr_cpu_lle_enabled()) {
            int is_store = (op == 0x3a);
            unsigned code = sr_cpu_data_access_fault(s, addr, 4u, is_store);
            if (code != 0u) {
                (void)sr_cpu_raise_data_fault(s, code, addr, s->pc);
                return SR_VFPU_OTHER;
            }
        }
        uint8_t idx[1];vreg_idx(vt,1,idx);
        if(op==0x32){s->vi[idx[0]]=MEM_R32(addr);return SR_VFPU_COMPUTE;}
        MEM_W32_PC(addr,s->vi[idx[0]],s->pc);return SR_VFPU_STATE;
    }
    if (op == 0x35 || op == 0x36 || op == 0x3d || op == 0x3e) {
        int vt=((w>>16)&0x1F)|((w&1)<<5),base=(w>>21)&0x1F;
        uint32_t addr=s->r[base]+(uint32_t)(int32_t)(int16_t)(w&0xFFFCu);
        uint8_t idx[4];vreg_idx(vt,4,idx);
        int store=(op==0x3d || op==0x3e);
        /* MEASURED (PSP-A3-09/10/11 plus PSP-A3-12..15): quads need 16-byte
         * alignment with the load/store code, checked here before the span test
         * like scalar loads/stores, so a fault leaves lanes and memory
         * untouched. lvl/lvr/svl/svr bypass with width 0, exactly like
         * lwl/lwr/swl/swr. PSP-A3-13 (sv.q+8 AdES), PSP-A3-14 (lv.q in a delay
         * slot: BD 1, EPC = branch) and PSP-A3-15 (lvl.q at odd completes)
         * confirm the guard; no VFPU alignment cell remains synthetic. */
        if ((op == 0x36 || op == 0x3e) && sr_cpu_lle_enabled()) {
            unsigned code = sr_cpu_data_access_fault(s, addr, 16u, store);
            if (code != 0u) {
                (void)sr_cpu_raise_data_fault(s, code, addr, s->pc);
                return SR_VFPU_OTHER;
            }
        }
        /* Quad memory ops are all-or-nothing (issue #184): a span that is not
         * entirely guest-readable (loads) or guest-writable (stores) rejects the
         * whole op BEFORE any destination lane or guest word is committed, so a
         * straddling/wrapped address can never partially mutate guest-visible
         * state. The check reuses the overflow-safe sr_guest_span_* helpers that
         * the scalar accessors already rely on, so the accepted set is identical
         * to per-lane MEM_R32/MEM_W32; only the commit ordering changes. The
         * rejected op returns SR_VFPU_ACCESS_REFUSED without consuming S/T/D
         * prefixes, so its caller names the refused access instead of reporting a
         * missing encoding. */
        int span_ok;
        uint32_t span_start=addr, span_len=16u;
        if (op == 0x36 || op == 0x3e) {
            /* lv.q / sv.q: the full 16-byte span, from addr upward. */
            span_ok = store ? sr_guest_span_writable(addr, 16u)
                            : sr_guest_span_readable(addr, 16u);
        } else {
            /* lvl/lvr/svl/svr: addr's word offset selects a sub-span of the
             * 16-byte window. Left forms touch [addr-offset*4, addr+4); right
             * forms touch [addr, addr+(4-offset)*4). Checked arithmetic is not
             * required beyond the helpers themselves: sr_inrange_n() validates
             * via phys subtraction, so a wrapped start near UINT32_MAX is
             * rejected, never aliased. */
            int offset=(int)((addr>>2)&3);
            if ((w&2)==0) { span_len=(uint32_t)(offset+1)*4u; span_start=addr-span_len+4u; }
            else          { span_len=(uint32_t)(4-offset)*4u; span_start=addr; }
            span_ok = store ? sr_guest_span_writable(span_start, span_len)
                            : sr_guest_span_readable(span_start, span_len);
        }
        if (!span_ok) {
            sr_oor(span_start, 0, store);
            return SR_VFPU_ACCESS_REFUSED;
        }
        if(op==0x36){for(int i=0;i<4;i++)s->vi[idx[i]]=MEM_R32(addr+(uint32_t)i*4);return SR_VFPU_COMPUTE;}
        if(op==0x3e){for(int i=0;i<4;i++)MEM_W32_PC(addr+(uint32_t)i*4,s->vi[idx[i]],s->pc);return SR_VFPU_STATE;}
        int offset=(int)((addr>>2)&3);
        if(op==0x35){
            if((w&2)==0){for(int i=0;i<=offset;i++)s->vi[idx[3-i]]=MEM_R32(addr-(uint32_t)i*4);}
            else{for(int i=0;i<=3-offset;i++)s->vi[idx[i]]=MEM_R32(addr+(uint32_t)i*4);}
            return SR_VFPU_COMPUTE;
        }
        if((w&2)==0){for(int i=0;i<=offset;i++)MEM_W32_PC(addr-(uint32_t)i*4,s->vi[idx[3-i]],s->pc);}
        else{for(int i=0;i<=3-offset;i++)MEM_W32_PC(addr+(uint32_t)i*4,s->vi[idx[i]],s->pc);}
        return SR_VFPU_STATE;
    }

    if (op == 0x37) {  /* (w>>24)&3: 0/1/2 = vpfxs/vpfxt/vpfxd, 3 = viim/vfim */
        int rn = (w >> 24) & 3;
        if (rn == 3) {  /* viim: signed 16-bit int immediate; vfim: float16 immediate */
            int vt = (w >> 16) & 0x7F;
            uint32_t imm = w & 0xFFFF;
            float d[1];
            if ((w >> 23) & 1) {  /* vfim: the half as vh2f maps it (sr_vfpu_h2f) */
                const uint32_t bits = sr_vfpu_h2f(imm);
                memcpy(d, &bits, 4);
            } else {
                d[0] = (float)(int16_t)imm;
            }
            uint8_t i0[1];
            vreg_idx(vt, 1, i0);
            sr_vwrite(s, i0, d, 1, s->vfpuCtrl[2]);
            eat_prefix(s);
            return SR_VFPU_COMPUTE;
        }
        uint32_t data = w & 0xFFFFF;
        if (rn == 2) data &= 0xFFF;
        s->vfpuCtrl[rn] = data;
        return SR_VFPU_STATE;
    }

    int n = vsize(w);
    int vd = w & 0x7F, vs = (w >> 8) & 0x7F, vt = (w >> 16) & 0x7F;
    uint8_t di[4], si[4], ti[4];

    if (op == 0x1b) {  /* VFPU3: vcmp (CC) / vmin / vmax / vscmp / vsge / vslt */
        int s3 = (w >> 23) & 7;
        if (s3 == 0) {  /* vcmp: set the CC register, no v[] output */
            int cond = w & 0xF;
            float a[4], b[4];
            vreg_idx(vs, n, si); vreg_idx(vt, n, ti);
            sr_vread(a, s, si, n, s->vfpuCtrl[0]);
            sr_vread(b, s, ti, n, s->vfpuCtrl[1]);
            int cc = 0, orv = 0, andv = 1, affected = (1 << 4) | (1 << 5);
            for (int i = 0; i < n; i++) {
                float x = sr_vfpu_ftz(a[i]), y = sr_vfpu_ftz(b[i]);
                int c;  /* 0 or 1: glibc's isinf() returns -1 for -inf (see codegen.py _vfpu3_vcmp) */
                switch (cond) {
                    case 0: c = 0; break;            case 1: c = x == y; break;
                    case 2: c = x < y; break;        case 3: c = x <= y; break;
                    case 4: c = 1; break;            case 5: c = x != y; break;
                    case 6: c = x >= y; break;       case 7: c = x > y; break;
                    case 8: c = x == 0.0f; break;    case 9: c = isnan(x) != 0; break;
                    case 10: c = isinf(x) != 0; break; case 11: c = isnan(x) || isinf(x); break;
                    case 12: c = x != 0.0f; break;   case 13: c = !isnan(x); break;
                    case 14: c = !isinf(x); break;   default: c = !(isnan(x) || isinf(x)); break;
                }
                cc |= (c << i); orv |= c; andv &= c; affected |= 1 << i;
            }
            s->vfpuCtrl[3] = (s->vfpuCtrl[3] & ~affected) | ((cc | (orv << 4) | (andv << 5)) & affected);
            eat_prefix(s); return SR_VFPU_STATE;
        }
        if (s3 == 2 || s3 == 3) {  /* vmin / vmax (PPSSPP Int_Vminmax, with NaN/inf int compare) */
            float a[4], b[4], d[4];
            vreg_idx(vd, n, di); vreg_idx(vs, n, si); vreg_idx(vt, n, ti);
            sr_vread(a, s, si, n, s->vfpuCtrl[0]);
            sr_vread(b, s, ti, n, s->vfpuCtrl[1]);
            for (int i = 0; i < n; i++) {
                int an = isnan(a[i]) || isinf(a[i]), bn = isnan(b[i]) || isinf(b[i]);
                if (an || bn) {
                    int32_t ai, bi;
                    memcpy(&ai, &a[i], 4); memcpy(&bi, &b[i], 4);
                    int32_t r;
                    if (s3 == 2) r = (ai < 0 && bi < 0) ? (bi < ai ? ai : bi) : (ai < bi ? ai : bi);
                    else r = (ai < 0 && bi < 0) ? (ai < bi ? ai : bi) : (bi < ai ? ai : bi);
                    memcpy(&d[i], &r, 4);
                } else {
                    /* A denormal compares as a zero, and a tie returns the second operand
                     * unflushed (unrecorded PSP read, PSP-3000, 2026-11-08, issue #326, probe case
                     * vfpu-basic-arith). */
                    const float fa = sr_vfpu_daz(a[i]), fb = sr_vfpu_daz(b[i]);
                    d[i] = s3 == 2 ? (fa < fb ? a[i] : b[i]) : (fb < fa ? a[i] : b[i]);
                }
            }
            sr_vfpu_zero_outside(d, n, s->vfpuCtrl[0], s->vfpuCtrl[1]);
            VFPU_NAN(s3 == 2 ? "vmin.s" : "vmax.s", d, n, a, n, b, n);
            sr_vwrite(s, di, d, n, s->vfpuCtrl[2]); eat_prefix(s); return SR_VFPU_COMPUTE;
        }
        if (s3 == 5 || s3 == 6 || s3 == 7) {  /* vscmp / vsge / vslt: lane compares as floats */
            /* Major 0x1B by bits 25..23: 0 vcmp, 2 vmin, 3 vmax, 5 vscmp, 6 vsge, 7 vslt. Slots 6/7
             * were decoded as vcmovt/vcmovf before 2026-10-10 (the conditional moves are the VFPU4
             * vcmov below), which broke the flagship's slerp sign term (issue #69). vsge and vslt
             * treat a NaN operand as unordered and write 0.0; vscmp orders the denormal-flushed
             * raw words by sign and magnitude (vscmp_lane). All 45 cells of PSP-VFPU-CMP-001
             * (PSP-3000, 2026-10-15) and the 30 vscmp cells of PSP-HLE-ISSUES-001 (2026-10-24,
             * captured) match these lanes. vsge and vslt compare a denormal as a zero
             * (PSP-VFPU-PREFIX-002). */
            float a[4], b[4], d[4];
            vreg_idx(vd, n, di); vreg_idx(vs, n, si); vreg_idx(vt, n, ti);
            sr_vread(a, s, si, n, s->vfpuCtrl[0]);
            sr_vread(b, s, ti, n, s->vfpuCtrl[1]);
            for (int i = 0; i < n; i++) {
                if (s3 == 5) d[i] = vscmp_lane(a[i], b[i]);
                else if (s3 == 6) d[i] = sr_vfpu_daz(a[i]) >= sr_vfpu_daz(b[i]) ? 1.0f : 0.0f;
                else d[i] = sr_vfpu_daz(a[i]) < sr_vfpu_daz(b[i]) ? 1.0f : 0.0f;
            }
            sr_vfpu_zero_outside(d, n, s->vfpuCtrl[0], s->vfpuCtrl[1]);
            VFPU_NAN(s3 == 5 ? "vscmp.s" : s3 == 6 ? "vsge.s" : "vslt.s", d, n, a, n, b, n);
            sr_vwrite(s, di, d, n, s->vfpuCtrl[2]); eat_prefix(s); return SR_VFPU_COMPUTE;
        }
        return SR_VFPU_OTHER;
    }

    if (op == 0x34) {
        /* Opcode 0x34 sub-dispatch by bits [25:21]: 3 = vcst, 0 = VV2Op,
         * 16-20 = vf2i/vi2f conversions. */
        int sub21 = (w >> 21) & 0x1F;
        /* PSP-VFPU-FORMS-001 (PSP-3000, 2026-10-28, issue #326): vh2f.s/.p, vuc2i.s,
         * vsocp.s/.p, vwbn.s and vrndf1.s/vrndf2.s. A form refuses, with no state
         * change, each prefix that no record covers (its own comment names those it takes) and
         * every other width; the one other width taken is vuc2i with .q size bits, which
         * pspautotests e37443a6 recorded on a PSP (see byte_unpack_q below). The rules
         * are the recomp.h helpers the generated code also
         * calls; none of these forms writes VFPU_CC. */
        const int forms_identity = s->vfpuCtrl[0] == 0xe4u && s->vfpuCtrl[1] == 0xe4u &&
                                   s->vfpuCtrl[2] == 0u;
        if (sub21 >= 24) {  /* vwbn: imm8 in bits 16-23 */
            /* S acts on the raw word as at any .s, a swizzle off lane 0 writes +0, T changes nothing
             * (PSP-VFPU-FORMS-001, PSP-VFPU-PREFIX-002). */
            float sf[1];
            uint32_t d[1];
            if (n != 1) return SR_VFPU_OTHER;
            vreg_idx(vs, 1, si); vreg_idx(vd, 1, di);
            sr_vread(sf, s, si, 1, s->vfpuCtrl[0]);
            d[0] = sr_vfpu_pfx_outside(s->vfpuCtrl[0], 1) ? 0u : sr_vfpu_wbn(sr_vfpu_bits(sf[0]), (w >> 16) & 0xFFu);
            vwrite_bits(s, di, d, 1, s->vfpuCtrl[2]);
            eat_prefix(s); return SR_VFPU_COMPUTE;
        }
        if (sub21 == 3) {  /* vcst: broadcast a constant */
            vreg_idx(vd, n, di);
            float d[4], c;
            memcpy(&c, &sr_cst_bits[(w >> 16) & 0x1F], sizeof c);
            for (int i = 0; i < n; i++) d[i] = c;
            sr_vwrite(s, di, d, n, s->vfpuCtrl[2]); eat_prefix(s); return SR_VFPU_COMPUTE;
        }
        if (sub21 == 21) {  /* vcmov: conditional move on the VFPU CC register */
            int tf = (w >> 19) & 1, imm3 = (w >> 16) & 7;
            float sv[4], d[4];
            vreg_idx(vs, n, si); vreg_idx(vd, n, di);
            sr_vread(sv, s, si, n, s->vfpuCtrl[0]);
            sr_vread(d, s, di, n, s->vfpuCtrl[1]);  /* vd is read as T */
            uint32_t cc = s->vfpuCtrl[3];
            if (imm3 != 6) {
                /* Condition 7 is always clear: vcmovt never moves and vcmovf always does, at any
                 * VFPU_CC (PSP-VFPU-UNMODELED-001 at .s, .p and .q and vcmovf.t; pspautotests
                 * 49ed32cd tests/cpu/vfpu/undefined.expected, recorded on a PSP, at .q). */
                const int bit = imm3 == 7 ? 0 : (int)((cc >> imm3) & 1);
                if (bit == !tf)
                    for (int i = 0; i < n; i++) d[i] = sv[i];
            } else {
                for (int i = 0; i < n; i++)
                    if ((int)((cc >> i) & 1) == !tf) d[i] = sv[i];
            }
            /* Moved or not, a lane with either operand from outside the width is +0 (PSP-VFPU-PREFIX-003). */
            sr_vfpu_zero_outside(d, n, s->vfpuCtrl[0], s->vfpuCtrl[1]);
            VFPU_NAN("vcmov.s", d, n, sv, n, d, n);
            sr_vwrite(s, di, d, n, s->vfpuCtrl[2]); eat_prefix(s); return SR_VFPU_COMPUTE;
        }
        if (sub21 == 2) {  /* VFPU9 group */
            int op9 = (w >> 16) & 0x1F;
            if (op9 == 5) {  /* vsocp.s/.p: each lane x -> (sat0(1 - x), sat0(x)) */
                /* T + S with S = (-x, x, -y, y) and T = the constants (1, 0, 1, 0). S keeps the
                 * user's abs and constant bits, T his abs bits, D its write mask; the swizzles, the
                 * S negates and the [0:1] saturation are the form's own (PSP-VFPU-FORMS-001,
                 * PSP-VFPU-PREFIX-002; a T negate, taken as for vocp, is not told apart). */
                float sv[4], tv[4];
                uint32_t d[4];
                if (n > 2) return SR_VFPU_OTHER;
                vreg_idx(vs, n, si); vreg_idx(vd, 2 * n, di);
                const uint8_t pair[4] = {si[0], si[n - 1], 0, 0};
                sr_vread(sv, s, pair, 2 * n, (s->vfpuCtrl[0] & 0xff00u) | 0x50000u | 0x50u);
                sr_vfpu_const_read(tv, s, 2 * n, 0x11u, s->vfpuCtrl[1]);
                for (int i = 0; i < 2 * n; i++) d[i] = vfpu_add_bits(sr_vfpu_bits(tv[i]), sr_vfpu_bits(sv[i]));
                vwrite_bits(s, di, d, 2 * n, (s->vfpuCtrl[2] & 0xf00u) | 0x55u);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if (op9 == 4) {  /* vocp: d = 1 - s, computed as forced prefixes per PPSSPP:
                              * S gains negate-all, T is forced to constant ONE (user T abs
                              * may swap the constant, negate still applies). A NaN lane
                              * gives 0x7f800001 whatever its sign and payload
                              * in the .s/.q cells (PSP-VFPU-WIDEROPS-001; pspautotests
                              * e37443a6 tests/cpu/vfpu/specials.expected). The .p/.t forms
                              * reuse the lane rule. */
                float sv[4], tv[4], d[4];
                vreg_idx(vs, n, si);
                sr_vread(sv, s, si, n, s->vfpuCtrl[0] | (0xFu << 16));
                sr_vread(tv, s, si, n, (s->vfpuCtrl[1] & ~0xFFu) | 0x55u | (0xFu << 12));
                for (int i = 0; i < n; i++)
                    d[i] = isnan(sv[i]) ? sr_vfpu_from_bits(0x7f800001u) : tv[i] + sv[i];
                /* A swizzle that leaves the width writes +0, not 1 (PSP-VFPU-PREFIX-002, .p). */
                sr_vfpu_zero_outside(d, n, s->vfpuCtrl[0], SR_VFPU_PFX_ID);
                vreg_idx(vd, n, di);
                VFPU_NAN("vocp.s", d, n, sv, n, tv, n);
                sr_vwrite(s, di, d, n, s->vfpuCtrl[2]); eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            /* vsgn, vbfy1, vbfy2 and vt4444 follow a PSP-3000 measurement (2026-10-24,
             * issue #326): 159 cells over vsgn.s, vbfy1.p/.q, vbfy2.q and vt4444.q, with
             * no prefix, negate-all and wzyx S prefixes. None of them writes VFPU_CC.
             * pspautotests 49ed32cd prefix_consume.expected adds one line each with the T
             * and D prefixes for vsgn.q, vbfy1.q and vbfy2.q; constant S lanes are UNMEASURED. */
            if (op9 == 0x0a) {  /* vsgn: +1 or -1 from the raw sign bit of any non-zero
                                 * word, NaN and Inf included; +-0 and denormals give +0 */
                /* vscmp against the constant 0, which T's abs bit turns into 3 (PSP-VFPU-PREFIX-002) */
                float sv[4], tv[4], d[4];
                vreg_idx(vs, n, si);
                sr_vread(sv, s, si, n, s->vfpuCtrl[0]);
                sr_vfpu_const_read(tv, s, n, 0u, s->vfpuCtrl[1]);
                for (int i = 0; i < n; i++) d[i] = vscmp_lane(sv[i], tv[i]);
                vreg_idx(vd, n, di);
                sr_vwrite(s, di, d, n, s->vfpuCtrl[2]); eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if ((op9 == 2 && (n == 2 || n == 4)) || (op9 == 3 && n == 4)) {
                /* vbfy1 (.p/.q) and vbfy2 (.q): d = S + T. S is vs under the user S prefix
                 * with a forced negate OR-ed in, on lanes (0,1,0,1) for vbfy1 and (0,0,1,1)
                 * for vbfy2. T is the raw vs re-swizzled (y,x,w,z) / (z,w,x,y) under the user
                 * T prefix's other bits (pspautotests 49ed32cd prefix_consume.expected vbfy1.q,
                 * recorded on a PSP, needs its constants; vbfy2 has the same form). A
                 * user S swizzle that selects a lane outside the width writes +0 to that
                 * lane, not 0 + T. Applying the user prefix and then a textbook butterfly
                 * disagrees with every prefixed cell measured. */
                uint32_t sp = s->vfpuCtrl[0], fneg = op9 == 2 ? 0xAu : 0xCu, d[4];
                float sv[4], tv[4];
                vreg_idx(vs, n, si);
                sr_vread(sv, s, si, n, sp | (fneg << 16));
                sr_vread(tv, s, si, n, sr_vfpu_swizzled_prefix(s->vfpuCtrl[1], op9 == 2 ? 0xb1u : 0x4eu));
                for (int i = 0; i < n; i++) {
                    uint32_t b, t;
                    if (!((sp >> (12 + i)) & 1u) && (int)((sp >> (2 * i)) & 3u) >= n) {
                        d[i] = 0u;
                        continue;
                    }
                    memcpy(&b, &sv[i], 4);
                    memcpy(&t, &tv[i], 4);
                    d[i] = vfpu_add_bits(b, t);
                }
                vreg_idx(vd, n, di);
                VFPU_NAN1(op9 == 2 ? "vbfy1" : "vbfy2", (const float *)d, n, sv, n);
                vwrite_bits(s, di, d, n, s->vfpuCtrl[2]); eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if ((op9 == 0 || op9 == 1 || op9 == 8 || op9 == 9) && n == 4) {
                /* vsrt1 (0), vsrt2 (1), vsrt3 (8), vsrt4 (9), .q only: as PSP-VFPU-SORT-001
                 * measured (2026-10-29, issue #326: 576 cells, 24 operand sets, three S
                 * prefixes, two identical passes), lane i is min or max of S[i] (vs under
                 * the user S prefix) and the RAW vs lane tsw[i], the user prefix not
                 * applied to it, as for vbfy. The compare is vscmp's sign-magnitude order
                 * after a denormal counts as a zero of its sign (vfpu_daz); the result is the
                 * raw word of the winner, NaNs and denormals included. On equal keys min
                 * returns S and max returns T, so min(+0, -0) is +0 and max(-0, +0) is +0.
                 * PSP-VFPU-PREFIX-002: S is read as given, T keeps the user's abs, constant and
                 * negate bits on its fixed lanes, D acts on the raw words. VFPU_CC is not
                 * written. */
                static const uint8_t min_lane[4][4] = {
                    {1, 0, 1, 0}, {1, 1, 0, 0}, {0, 1, 0, 1}, {0, 0, 1, 1},
                };
                const int form = op9 == 0 ? 0 : op9 == 1 ? 1 : op9 == 8 ? 2 : 3;
                float sv[4], tv[4];
                uint32_t d[4];
                vreg_idx(vs, 4, si);
                sr_vread(sv, s, si, 4, s->vfpuCtrl[0]);
                sr_vread(tv, s, si, 4, sr_vfpu_swizzled_prefix(s->vfpuCtrl[1], (form & 1) ? 0x1bu : 0xb1u));
                for (int i = 0; i < 4; i++) {
                    const uint32_t a = sr_vfpu_bits(sv[i]), b = sr_vfpu_bits(tv[i]);
                    const int64_t ka = vfpu_sm_key(vfpu_daz(a)), kb = vfpu_sm_key(vfpu_daz(b));
                    d[i] = min_lane[form][i] ? (kb < ka ? b : a) : (ka > kb ? a : b);
                }
                vreg_idx(vd, 4, di);
                vwrite_bits(s, di, d, 4, s->vfpuCtrl[2]);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if ((op9 == 6 || op9 == 7) && n >= 2) {
                /* vfad (6) and vavg (7) at .p/.t/.q: d = the VFPU dot adder over S and a T
                 * of 1.0 (vfad) or 1/n (vavg: 0.5, 0x3eaaaaab, 0.25), as PSP-VFPU-FUNNEL-001
                 * measured (2026-10-29, issue #326, sr_vfpu_dot_bits in recomp.c). The S prefix was
                 * measured as negation on any lane and swizzles inside the width (no prefix,
                 * negate-all, and wzyx with lanes 0/2 negated at .q). .s is UNMEASURED and
                 * refused. Neither form writes VFPU_CC.
                 * pspautotests 49ed32cd (recorded on a PSP) adds the T and D prefixes and the
                 * lanes past the width: T is a constant in all four lanes with the user's
                 * negate bits kept, D is lane 0's (prefix_consume.expected, prefix_lanes.expected
                 * vfad.t, vavg.t). PSP-VFPU-PREFIX-002 adds S abs, constants and swizzles that leave
                 * the width (sr_vfpu_read4), and T's abs bits: vfad keeps the user's, vavg has its
                 * own. */
                static const uint32_t avg[4] = {0x55u, 0x3u * 0x55u, 0xf55u, 0xfaau}; /* 1, 1/2, 1/3, 1/4 */
                const uint32_t tp = s->vfpuCtrl[1];
                float sv[4], tv[4], d[1];
                vreg_idx(vs, n, si); vreg_idx(vd, 1, di);
                sr_vfpu_read4(sv, s, si, n, s->vfpuCtrl[0]);
                if (op9 == 6) sr_vfpu_const_read(tv, s, 4, 0x55u, tp);
                else sr_vfpu_const_read(tv, s, 4, avg[n - 1] & 0xffu, (tp & 0xf0000u) | (avg[n - 1] & 0xf00u));
                d[0] = sr_vfpu_sop(sv, tv, 4);
                sr_vwrite(s, di, d, 1, s->vfpuCtrl[2]);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if (op9 == 0x19 && n == 4) {  /* vt4444.q: four 32-bit colours -> a pair of
                                           * 16-bit ones, d[j] = c(s[2j]) | c(s[2j+1]) << 16.
                                           * The S prefix acts on the raw words, T changes
                                           * nothing, and D saturates and masks the packed
                                           * words as floats (PSP-VFPU-PREFIX-002). */
                float sf[4];
                uint32_t sv[4], d[2];
                vreg_idx(vs, 4, si);
                sr_vread(sf, s, si, 4, s->vfpuCtrl[0]);
                memcpy(sv, sf, sizeof sv);
                for (int j = 0; j < 2; j++)
                    d[j] = vt4444_pack(sv[2 * j]) | (vt4444_pack(sv[2 * j + 1]) << 16);
                vreg_idx(vd, 2, di);
                vwrite_bits(s, di, d, 2, s->vfpuCtrl[2]);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if ((op9 == 0x1a || op9 == 0x1b) && n == 4) {
                /* vt5551.q (0x1a) / vt5650.q (0x1b): four colours to a pair, packed as
                 * vt4444.q packs them. pspautotests e37443a6 tests/cpu/vfpu colors.expected
                 * and overlap.expected (recorded on a PSP): the four
                 * colours FFFF00FF, 801100FF, 7F5500FF and 00AA00FF give FC1F, 881F, 281F,
                 * 541F (5551) and F81F, 101F, 501F, A81F (5650), and the in-place
                 * C000, C000 form reads every source before writing. The prefixes act as on
                 * vt4444.q (PSP-VFPU-PREFIX-002). */
                float sf[4];
                uint32_t sv[4], d[2];
                vreg_idx(vs, 4, si);
                sr_vread(sf, s, si, 4, s->vfpuCtrl[0]);
                memcpy(sv, sf, sizeof sv);
                for (int j = 0; j < 2; j++)
                    d[j] = op9 == 0x1a ? vt5551_pack(sv[2 * j]) | (vt5551_pack(sv[2 * j + 1]) << 16)
                                       : vt5650_pack(sv[2 * j]) | (vt5650_pack(sv[2 * j + 1]) << 16);
                vreg_idx(vd, 2, di);
                vwrite_bits(s, di, d, 2, s->vfpuCtrl[2]);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            return SR_VFPU_OTHER;
        }
        if (sub21 == 1) {  /* VFPU7: integer expand/pack conversions */
            int idx7 = (w >> 16) & 0x1F;
            /* vc2i and vuc2i with .q size bits: pspautotests e37443a6 tests/cpu/vfpu
             * convert.expected (recorded on a PSP) runs the words 0xd0398081 and 0xd0388081
             * (C010, S000), and the PSP widens the one word S000 as the .s forms do. A source
             * field with bit 5 or 6 set names another word as a quad than as a single, so it
             * stays unsupported, with the .p and .t size bits; tools/codegen.py
             * _byte_unpack_source_ok is the same test. */
            const int byte_unpack_q = n == 4 && !(vs & 0x60);
            if (idx7 == 27) {  /* vs2i: each 16-bit half of a lane widens to one 32-bit lane.
                                * Output is double-width: .s -> pair, .p -> quad (PPSSPP
                                * Int_Vx2i). Low half lands in the even lane's high bits. */
                int sz = n >= 3 ? 2 : n, oz = sz * 2;
                uint32_t sv[4], d[4] = {0, 0, 0, 0};
                if (sr_vfpu_unpack_unrecorded(s->vfpuCtrl[0], sz)) return SR_VFPU_OTHER;
                vreg_idx(vs, n, si);
                sr_vread((float *)sv, s, si, sz, s->vfpuCtrl[0]);
                for (int i = 0; i < sz; i++) {
                    d[i * 2]     = (sv[i] & 0xFFFFu) << 16;
                    d[i * 2 + 1] = sv[i] & 0xFFFF0000u;
                }
                vreg_idx(vd, oz, di);
                sr_vwrite(s, di, (float *)d, oz, s->vfpuCtrl[2]);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if (idx7 >= 28) {  /* vi2uc (28) / vi2c (29) / vi2us (30) / vi2s (31): pack
                                * 32-bit int lanes into bytes/shorts (PPSSPP Int_Vi2x). */
                int c = idx7 - 28, oz;
                int32_t sv[4];
                uint32_t d[2] = {0, 0};
                /* As for the unpacks above, a swizzle out of the pair replays an earlier word
                 * (PSP-VFPU-PREFIX-002: vi2us.p, vi2s.p). */
                if (c >= 2 && n <= 2 && sr_vfpu_unpack_unrecorded(s->vfpuCtrl[0], 2)) return SR_VFPU_OTHER;
                vreg_idx(vs, 4, si);
                sr_vread((float *)sv, s, si, 4, s->vfpuCtrl[0]);
                if (c == 0) {          /* vi2uc: clamp negatives to 0, keep top 8 magnitude bits */
                    for (int i = 0; i < 4; i++) {
                        int32_t v = sv[i];
                        if (v < 0) v = 0;
                        v >>= 23;
                        d[0] |= ((uint32_t)v & 0xFFu) << (i * 8);
                    }
                    oz = 1;
                } else if (c == 1) {   /* vi2c: raw top byte of each lane */
                    for (int i = 0; i < 4; i++)
                        d[0] |= (((uint32_t)sv[i] >> 24) & 0xFFu) << (i * 8);
                    oz = 1;
                } else {               /* vi2us (c==2) / vi2s (c==3): two lanes per short pair */
                    int elems = (n + 1) / 2;
                    for (int i = 0; i < elems; i++) {
                        if (c == 2) {
                            int32_t lo = sv[i * 2], hi = sv[i * 2 + 1];
                            if (lo < 0) lo = 0;
                            if (hi < 0) hi = 0;
                            lo >>= 15; hi >>= 15;
                            d[i] = ((uint32_t)lo & 0xFFFFu) | (((uint32_t)hi & 0xFFFFu) << 16);
                        } else {
                            uint32_t lo = (uint32_t)sv[i * 2] >> 16, hi = (uint32_t)sv[i * 2 + 1] >> 16;
                            d[i] = (lo & 0xFFFFu) | (hi << 16);
                        }
                    }
                    oz = n >= 3 ? 2 : 1;
                }
                vreg_idx(vd, oz, di);
                sr_vwrite(s, di, (float *)d, oz, s->vfpuCtrl[2]);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if (idx7 == 0 && n == 1) {
                /* vrnds.s: seed the random unit (PSP-VFPU-FORMS2-001). No VFPU register
                 * changes and VFPU_CC is not written. The seed is S read as at any .s, on the raw
                 * word; T and D change nothing (PSP-VFPU-PREFIX-002). */
                float sf[1];
                vreg_idx(vs, 1, si);
                sr_vread(sf, s, si, 1, s->vfpuCtrl[0]);
                sr_vfpu_rnd_seed(&s->vfpuCtrl[8], sr_vfpu_bits(sf[0]));
                eat_prefix(s); return SR_VFPU_STATE;
            }
            if (idx7 >= 1 && idx7 <= 3) {
                /* vrndi / vrndf1 / vrndf2: one step of the random unit per lane, the LAST
                 * lane first. vrndi.s follows PSP-HLE-ISSUES-001 (issue #326; the step is
                 * sr_vfpu_rnd_step), vrndf1.s/vrndf2.s PSP-VFPU-FORMS-001 (a float of
                 * [1, 2) / [2, 4)) and .p/.t/.q PSP-VFPU-FORMS2-001 (144 cells). S and T change
                 * nothing. D acts on the last lane alone, by the fields of lane 0: its mask bit
                 * holds the lane, and its saturation reads vrndf1/vrndf2's word, not vrndi's
                 * (PSP-VFPU-PREFIX-002, .s and .q). VFPU_CC is not written. */
                uint32_t d[4];
                for (int i = n - 1; i >= 0; i--)
                    d[i] = idx7 == 1 ? sr_vfpu_rnd_step(&s->vfpuCtrl[8])
                                     : sr_vfpu_rndf_step(&s->vfpuCtrl[8], idx7 == 3);
                vreg_idx(vd, n, di);
                for (int i = 0; i < n - 1; i++) s->vi[di[i]] = d[i];
                vwrite_bits(s, di + n - 1, d + n - 1, 1, idx7 == 1 ? s->vfpuCtrl[2] & 0xf00u : s->vfpuCtrl[2]);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if (idx7 == 18 && (n == 2 || n == 4)) {
                /* vf2h.p/.q (PSP-VFPU-FORMS2-001): source lanes in pairs to packed halves,
                 * low lane in the low half; the output is half width (.p -> one word, .q
                 * -> a pair). The S prefix was measured with no prefix, negate-all and
                 * wzyx with lanes 0 and 2 negated (336 cells): a lane takes the raw word
                 * its swizzle names, then the negate bit; a swizzle outside the width
                 * reads +0, negate ignored. PSP-VFPU-PREFIX-002 adds abs and constants, read as
                 * for any other form. pspautotests 49ed32cd prefix_consume.expected (recorded on a
                 * PSP): the T prefix changes nothing, and the D saturation reads the packed word as
                 * a float. */
                float sf[4];
                uint32_t d[2];
                vreg_idx(vs, n, si);
                sr_vread(sf, s, si, n, s->vfpuCtrl[0]);
                sr_vfpu_zero_outside(sf, n, s->vfpuCtrl[0], SR_VFPU_PFX_ID);
                for (int j = 0; j < n / 2; j++)
                    d[j] = sr_vfpu_f2h(sr_vfpu_bits(sf[2 * j])) | (sr_vfpu_f2h(sr_vfpu_bits(sf[2 * j + 1])) << 16);
                vreg_idx(vd, n / 2, di);
                vwrite_bits(s, di, d, n / 2, s->vfpuCtrl[2]);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if ((idx7 == 24 || idx7 == 25) && ((n == 1 && !sr_vfpu_unpack_unrecorded(s->vfpuCtrl[0], 1)) ||
                                               (byte_unpack_q && forms_identity))) {
                /* vuc2i.s (24, PSP-VFPU-FORMS-001) and vc2i.s (25, PSP-VFPU-FORMS2-001): the
                 * four bytes of one word, low first, to a quad. The .q size bits read the same
                 * one word, under identity prefixes only (byte_unpack_q above). pspautotests
                 * 49ed32cd prefix_unpack.expected (recorded on a PSP) gives the prefixes: S acts
                 * on the raw word, a constant being its float's word (abs and constants recorded
                 * for vuc2i), T changes nothing, and D saturates each lane as a float and masks
                 * it. A swizzle off lane 0 replays an earlier word of the prefix unit and is
                 * refused. */
                float sv[1];
                uint32_t x, d[4];
                vreg_idx(vs, 1, si); vreg_idx(vd, 4, di);
                sr_vread(sv, s, si, 1, s->vfpuCtrl[0]);
                memcpy(&x, sv, 4);
                for (int i = 0; i < 4; i++)
                    d[i] = idx7 == 24 ? sr_vfpu_uc2i(x >> (8 * i)) : sr_vfpu_c2i(x >> (8 * i));
                vwrite_bits(s, di, d, 4, s->vfpuCtrl[2]);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if (idx7 == 19 && n <= 2) {
                /* vh2f.s/.p: each source word's low then high half to a float32; the
                 * output is double width (.s -> pair, .p -> quad). Sources are read first,
                 * so the in-place form (measured) is the same as a disjoint one. PSP-VFPU-FORMS-001
                 * records the S negate and swizzle (a lane outside the width reads +0, then
                 * negated), pspautotests 49ed32cd prefix_consume.expected the D saturation and a
                 * T prefix that changes nothing, PSP-VFPU-PREFIX-002 abs (bit 31 of the word) and
                 * constants (their float's word). */
                float sf[2];
                uint32_t sv[2], d[4];
                vreg_idx(vs, n, si); vreg_idx(vd, 2 * n, di);
                sr_vread(sf, s, si, n, s->vfpuCtrl[0]);
                memcpy(sv, sf, sizeof(sv[0]) * (size_t)n);
                for (int i = 0; i < n; i++) {
                    d[2 * i] = sr_vfpu_h2f(sv[i] & 0xFFFFu);
                    d[2 * i + 1] = sr_vfpu_h2f(sv[i] >> 16);
                }
                vwrite_bits(s, di, d, 2 * n, s->vfpuCtrl[2]);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if (idx7 == 26 && ((n <= 2 && !sr_vfpu_unpack_unrecorded(s->vfpuCtrl[0], n)) ||
                               (w == 0xd03a8008u && forms_identity))) {
                /* vus2i.s/.p: each source word's low then high half, zero-extended and
                 * shifted left by 15, to a double-width result (.s -> pair, .p -> quad).
                 * Sources are read first, so the in-place form is the same as a disjoint
                 * one. PSP-VFPU-RESERVED-001: the measured .t word C200, C000 reads
                 * two words and writes four, as .p does. Other wider words stop. The prefixes
                 * act as on vuc2i.s above (pspautotests 49ed32cd prefix_unpack.expected and
                 * prefix_consume.expected record vus2i.p). */
                const int lanes = n > 2 ? 2 : n;
                float sf[2];
                uint32_t sv[2], d[4];
                vreg_idx(vs, lanes, si); vreg_idx(vd, 2 * lanes, di);
                sr_vread(sf, s, si, lanes, s->vfpuCtrl[0]);
                memcpy(sv, sf, sizeof(sv[0]) * (size_t)lanes);
                for (int i = 0; i < lanes; i++) {
                    d[2 * i] = sr_vfpu_us2i(sv[i]);
                    d[2 * i + 1] = sr_vfpu_us2i(sv[i] >> 16);
                }
                vwrite_bits(s, di, d, 2 * lanes, s->vfpuCtrl[2]);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            /* Forms outside the supported widths, operands or prefixes stop here. */
            return SR_VFPU_OTHER;
        }
        if (sub21 >= 16 && sub21 <= 19) {  /* vf2in / vf2iz / vf2iu / vf2id: float -> s32
                                            * with 2^imm scale and explicit PSP rounding. */
            unsigned scale = (w >> 16) & 0x1F;
            float sv[4];
            uint32_t d[4];
            vreg_idx(vs, n, si); vreg_idx(vd, n, di);
            sr_vread(sv, s, si, n, s->vfpuCtrl[0]);
            for (int i = 0; i < n; i++)
                d[i] = sr_vfpu_to_word(sv[i], sub21 - 16u, scale);
            /* PSP ignores destination saturation for the integer result. Write
             * the integer union member directly: treating uint32_t storage as
             * float would violate strict aliasing and could disturb NaN-shaped
             * integer result words. Destination write-mask bits still apply. */
            for (int i = 0; i < n; i++)
                if (!((s->vfpuCtrl[2] >> (8 + i)) & 1u)) s->vi[di[i]] = d[i];
            eat_prefix(s); return SR_VFPU_COMPUTE;
        }
        if (sub21 == 20) {  /* vi2f: s32 -> float scaled by 2^-imm (exact in float) */
            float mult = 1.0f / (float)(1u << ((w >> 16) & 0x1F));
            int32_t sv[4];
            float d[4];
            vreg_idx(vs, n, si); vreg_idx(vd, n, di);
            sr_vread((float *)sv, s, si, n, s->vfpuCtrl[0]);
            for (int i = 0; i < n; i++) d[i] = (float)sv[i] * mult;
            sr_vwrite(s, di, d, n, s->vfpuCtrl[2]);
            eat_prefix(s); return SR_VFPU_COMPUTE;
        }
        if (sub21 != 0)
            return SR_VFPU_OTHER;
        int optype = (w >> 16) & 0x1F;
        vreg_idx(vd, n, di);
        float d[4];
        if (optype == 3 || optype == 6 || optype == 7) {
            /* vidt / vzero / vone: constants under S's negate bits (prefix_consume.expected), and under its
             * abs bits as PSP-VFPU-PREFIX-002 records for vmidt.q */
            const uint32_t one = optype == 6 ? 0u : optype == 7 ? 0x55u : 1u << (2 * (vd & (n >= 3 ? 3 : 1)));
            sr_vfpu_const_read(d, s, n, one, s->vfpuCtrl[0]);
            sr_vwrite(s, di, d, n, s->vfpuCtrl[2]); eat_prefix(s); return SR_VFPU_COMPUTE;
        }
        float v[4];
        /* vnrcp, vnsin, vrexp2 and vnasin set the S negate bit themselves, so the user's changes nothing
         * (PSP-VFPU-PREFIX-002 and -003: vnrcp, vrexp2 and vnsin; INFERRED for vnasin). */
        const int form_neg = optype == 24 || optype == 26 || optype == 28 || optype == 31;
        const uint32_t sp = form_neg ? s->vfpuCtrl[0] & ~0x10000u : s->vfpuCtrl[0], dp = s->vfpuCtrl[2];
        vreg_idx(vs, n, si);
        if (optype >= 16) sr_vfpu_last_lane_read(v, s, si, n, sp);
        else sr_vread(v, s, si, n, optype == 1 ? sr_vfpu_abs_prefix(sp) : optype == 2 ? sr_vfpu_neg_prefix(sp) : sp);
        for (int i = 0; i < n; i++) {
            switch (optype) {
                case 0: case 1: case 2: d[i] = v[i]; break;
                case 4: d[i] = v[i] <= 0.0f ? 0.0f : (v[i] > 1.0f ? 1.0f : v[i]); break;
                case 5: d[i] = v[i] < -1.0f ? -1.0f : (v[i] > 1.0f ? 1.0f : v[i]); break;
                case 16: d[i] = sr_vfpu_rcp(v[i]); break;
                case 17: d[i] = sr_vfpu_rsqrt(v[i]); break;
                case 18: d[i] = sr_vfpu_sin(v[i]); break;
                case 19: d[i] = sr_vfpu_cos(v[i]); break;
                case 20: d[i] = sr_vfpu_exp2(v[i]); break;
                case 21: d[i] = sr_vfpu_log2(v[i]); break;
                case 22: d[i] = sr_vfpu_sqrt(v[i]); break;
                case 23: d[i] = sr_vfpu_asin(v[i]); break;
                case 24: d[i] = -sr_vfpu_rcp(v[i]); break;
                case 25: d[i] = -sr_vfpu_rsqrt(v[i]); break;
                case 26: d[i] = -sr_vfpu_sin(v[i]); break;
                case 27: d[i] = -sr_vfpu_cos(v[i]); break;
                /* optype 28 is vrexp2, exp2(-x), not a negated exp2: a PSP-3000 returned 1.0
                 * for zero and 2.0 for -1.0 (PSP-VFPU-TRANSCENDENTAL-001, 2026-10-15). */
                case 28: d[i] = sr_vfpu_exp2(-v[i]); break;
                case 29: d[i] = -sr_vfpu_log2(v[i]); break;
                case 30: d[i] = -sr_vfpu_sqrt(v[i]); break;
                case 31: d[i] = -sr_vfpu_asin(v[i]); break;
                default: return SR_VFPU_OTHER;
            }
        }
        if (optype >= 16) sr_vfpu_last_lane_zero(d, n, sp, SR_VFPU_PFX_ID);
        else sr_vfpu_zero_outside(d, n, sp, SR_VFPU_PFX_ID); /* vneg.t: +0, not -0 (PSP-VFPU-PREFIX-003) */
        VFPU_NAN1(optype <= 5 ? "vv2op.s" : "vtrig.s", d, n, v, n);
        if (optype >= 16) sr_vfpu_last_lane_write(s, di, d, n, dp);
        else sr_vwrite(s, di, d, n, optype == 5 ? dp & 0xf00u : dp); /* vsat1's own [-1:1] replaces D's */
        eat_prefix(s); return SR_VFPU_COMPUTE;
    }

    int sub = (w >> 23) & 7;

    if ((op == 0x18 && (sub == 0 || sub == 1 || sub == 7)) || (op == 0x19 && sub == 0)) {
        float a[4], b[4], d[4];
        const uint32_t sp = s->vfpuCtrl[0], tp = s->vfpuCtrl[1], dp = s->vfpuCtrl[2];
        const int vdiv = sub == 7;
        vreg_idx(vd, n, di); vreg_idx(vs, n, si); vreg_idx(vt, n, ti);
        if (vdiv) {
            sr_vfpu_last_lane_read(a, s, si, n, sp);
            sr_vfpu_last_lane_read(b, s, ti, n, tp);
        } else {
            sr_vread(a, s, si, n, sp);
            sr_vread(b, s, ti, n, tp);
        }
        for (int i = 0; i < n; i++)
            d[i] = op == 0x19 ? sr_vfpu_mul(a[i], b[i])
                  : sub == 0 ? sr_vfpu_add(a[i], b[i]) : sub == 1 ? sr_vfpu_sub(a[i], b[i]) : sr_vfpu_div(a[i], b[i]);
        if (vdiv) sr_vfpu_last_lane_zero(d, n, sp, tp);
        else sr_vfpu_zero_outside(d, n, sp, tp);
        VFPU_NAN(op == 0x19 ? "vmul.s" : sub == 0 ? "vadd.s"
                 : sub == 1 ? "vsub.s" : "vdiv.s", d, n, a, n, b, n);
        if (vdiv) sr_vfpu_last_lane_write(s, di, d, n, dp);
        else sr_vwrite(s, di, d, n, dp);
        eat_prefix(s); return SR_VFPU_COMPUTE;
    }
    if (op == 0x19 && sub == 1) {  /* vdot */
        float a[4], b[4], dd[1];
        vreg_idx(vs, n, si); vreg_idx(vt, n, ti);
        uint8_t dst[1]; vreg_idx(vd, 1, dst);
        dd[0] = sr_vfpu_dot4(a, b, s, si, s->vfpuCtrl[0], ti, s->vfpuCtrl[1], n);
        VFPU_NAN("vdot.s", dd, 1, a, n, b, n);
        sr_vwrite(s, dst, dd, 1, s->vfpuCtrl[2]); eat_prefix(s); return SR_VFPU_COMPUTE;
    }
    if (op == 0x19 && sub == 6) {  /* vdet .p/.t/.q */
        /* sr_vfpu_det (recomp.h) without a prefix. Under one, a sum over four lanes with T as (y, -x, z, w)
         * and lane 0's D fields (PSP-VFPU-PREFIX-002, .p; -003, .t and .q). vdet.s is unrecorded and fails
         * closed. */
        float a[4], b[4], dd[1];
        uint8_t dst[1];
        if (n == 1) return SR_VFPU_OTHER;
        vreg_idx(vs, n, si); vreg_idx(vt, n, ti); vreg_idx(vd, 1, dst);
        if (!sr_vfpu_pfx_none(s)) {
            dd[0] = sr_vfpu_dot4(a, b, s, si, s->vfpuCtrl[0], ti, sr_vfpu_vdet_t(s->vfpuCtrl[1]), n);
        } else {
            sr_vread(a, s, si, n, SR_VFPU_PFX_ID);
            sr_vread(b, s, ti, n, SR_VFPU_PFX_ID);
            dd[0] = sr_vfpu_det(a, b, n);
        }
        VFPU_NAN("vdet", dd, 1, a, n, b, n);
        sr_vwrite(s, dst, dd, 1, s->vfpuCtrl[2]);
        eat_prefix(s); return SR_VFPU_COMPUTE;
    }
    if (op == 0x18 && sub == 2) {  /* vsbn.s */
        /* sr_vfpu_sbn (recomp.h) with the prefixes as at any .s, on the raw words
         * (PSP-VFPU-PREFIX-002; its T words cannot tell a T prefix from none). The other widths are
         * unrecorded and fail closed. */
        float a[1], b[1];
        uint32_t d[1];
        if (n != 1) return SR_VFPU_OTHER;
        vreg_idx(vd, 1, di); vreg_idx(vs, 1, si); vreg_idx(vt, 1, ti);
        sr_vread(a, s, si, 1, s->vfpuCtrl[0]);
        sr_vread(b, s, ti, 1, s->vfpuCtrl[1]);
        d[0] = sr_vfpu_sbn(sr_vfpu_bits(a[0]), sr_vfpu_bits(b[0]));
        vwrite_bits(s, di, d, 1, s->vfpuCtrl[2]);
        eat_prefix(s); return SR_VFPU_COMPUTE;
    }
    if (op == 0x19 && sub == 4) {  /* vhdp */
        float a[4], b[4], dd[1];
        vreg_idx(vs, n, si); vreg_idx(vt, n, ti);
        uint8_t dst[1]; vreg_idx(vd, 1, dst);
        /* S's last lane is not read: vhdp ends in 1.0 * b[n-1], that 1.0 under the user's abs and
         * negate (PSP-VFPU-PREFIX-002, .q; -003, .p and .t; INFERRED for .s) */
        dd[0] = sr_vfpu_dot4(a, b, s, si, sr_vfpu_one_lane(s->vfpuCtrl[0], n - 1), ti, s->vfpuCtrl[1], n);
        VFPU_NAN("vhdp.s", dd, 1, a, n, b, n);
        sr_vwrite(s, dst, dd, 1, s->vfpuCtrl[2]); eat_prefix(s); return SR_VFPU_COMPUTE;
    }
    if (op == 0x19 && sub == 5) {  /* vcrs */
        float a[4], b[4], d[4];
        /* vcrs is the triple-vector form only. Reject reserved widths before
         * reading sources. Use the vmul rule for each product, with the evidence limits
         * documented in recomp.h. */
        if (n != 3) return SR_VFPU_OTHER;
        vreg_idx(vd, n, di); vreg_idx(vs, n, si); vreg_idx(vt, n, ti);
        sr_vread(a, s, si, n, sr_vfpu_swizzled_prefix(s->vfpuCtrl[0], SR_VFPU_VCRS_S));
        sr_vread(b, s, ti, n, sr_vfpu_swizzled_prefix(s->vfpuCtrl[1], SR_VFPU_VCRS_T));
        for (int i = 0; i < n; i++) d[i] = sr_vfpu_mul(a[i], b[i]);
        VFPU_NAN("vcrs.t", d, n, a, n, b, n);
        sr_vwrite(s, di, d, n, s->vfpuCtrl[2]); eat_prefix(s); return SR_VFPU_COMPUTE;
    }
    if (op == 0x19 && sub == 2) {  /* vscl */
        float a[4], b[4], d[4];
        uint8_t sc[1]; vreg_idx(vt, 1, sc);
        vreg_idx(vd, n, di); vreg_idx(vs, n, si);
        sr_vread(a, s, si, n, s->vfpuCtrl[0]);
        sr_vfpu_scalar_read(b, s, sc[0], n, s->vfpuCtrl[1]);
        for (int i = 0; i < n; i++) d[i] = sr_vfpu_mul(a[i], b[i]);
        sr_vfpu_zero_outside(d, n, s->vfpuCtrl[0], SR_VFPU_PFX_ID);
        VFPU_NAN("vscl.s", d, n, a, n, b, n);
        sr_vwrite(s, di, d, n, s->vfpuCtrl[2]); eat_prefix(s); return SR_VFPU_COMPUTE;
    }

    if (op == 0x3c && sub == 0) {  /* vmmul */
        int side = n;
        float r[16];
        for (int a = 0; a < side; a++)
            for (int b = 0; b < side; b++) {
                float ta[4], tb[4];
                for (int c = 0; c < side; c++) {
                    ta[c] = s->v[mreg_idx(vs, side, b, c)];
                    tb[c] = s->v[mreg_idx(vt, side, a, c)];
                }
                r[a * side + b] = sr_vfpu_sop(ta, tb, side);
            }
        /* Only the last element takes the prefixes, as a vdot does (PSP-VFPU-PREFIX-002, .q;
         * -003, .p and .t; INFERRED for .s). */
        float last[1], sa[4], ta[4];
        uint8_t dst[1];
        for (int k = 0; k < side; k++) {
            si[k] = (uint8_t)mreg_idx(vs, side, side - 1, k);
            ti[k] = (uint8_t)mreg_idx(vt, side, side - 1, k);
        }
        last[0] = r[side * side - 1] = sr_vfpu_dot4(sa, ta, s, si, s->vfpuCtrl[0], ti, s->vfpuCtrl[1], side);
        dst[0] = (uint8_t)mreg_idx(vd, side, side - 1, side - 1);
#ifdef SR_NAN_TRAP
        {   float _nt_in[32]; int _nt_n = 0;
            for (int a = 0; a < side; a++)
                for (int b = 0; b < side; b++) _nt_in[_nt_n++] = s->v[mreg_idx(vs, side, b, a)];
            for (int a = 0; a < side; a++)
                for (int b = 0; b < side; b++) _nt_in[_nt_n++] = s->v[mreg_idx(vt, side, a, b)];
            VFPU_NAN1("vmmul", r, side * side, _nt_in, _nt_n); }
#endif
        for (int a = 0; a < side; a++)
            for (int b = 0; b < side; b++)
                if (a + b < 2 * side - 2) s->v[mreg_idx(vd, side, a, b)] = r[a * side + b];
        sr_vwrite(s, dst, last, 1, s->vfpuCtrl[2]);
        eat_prefix(s); return SR_VFPU_COMPUTE;
    }
    if (op == 0x3c && (sub == 1 || sub == 2 || sub == 3)) {  /* vtfm / vhtfm */
        /* The prefixes act on the last result lane alone, as a vdot of the matrix row and the vector
         * (pspautotests 49ed32cd prefix_consume.expected; PSP-VFPU-PREFIX-002: vtfm4.q, vhtfm4.q; -003:
         * vtfm2.p, vhtfm2.p, vtfm3.t, vhtfm3.t). Size bits that no assembler writes stop with a prefix. */
        int ins = sub, side = ins + 1, tn = n < ins + 1 ? n : ins + 1;
        const int prefixed = !sr_vfpu_pfx_none(s);
        if (prefixed && n != ins && n != side) return SR_VFPU_OTHER;
        vreg_idx(vt, side, ti); vreg_idx(vd, side, di);
        float r[4];
        for (int i = 0; i < side; i++) {
            float ta[4], tb[4];
            int tc = tn;
            for (int k = 0; k < tn; k++) {
                ta[k] = s->v[mreg_idx(vs, side, i, k)];
                tb[k] = s->v[ti[k]];
            }
            if (ins >= n) {  /* vhtfm: the homogeneous term is the matrix element times 1.0 */
                ta[tc] = s->v[mreg_idx(vs, side, i, ins)];
                tb[tc++] = 1.0f;
            }
            r[i] = sr_vfpu_sop(ta, tb, tc);
        }
        if (prefixed) {
            float sa[4], ta[4];
            for (int k = 0; k < side; k++) si[k] = (uint8_t)mreg_idx(vs, side, ins, k);
            r[ins] = sr_vfpu_dot4(sa, ta, s, si, s->vfpuCtrl[0], ti,
                                  ins >= n ? sr_vfpu_one_lane(s->vfpuCtrl[1], ins) : s->vfpuCtrl[1], side);
        }
#ifdef SR_NAN_TRAP
        /* Two operand groups, matrix then vector: the vector lanes are consumed
         * just as much as the matrix lanes, so a report that omitted them would
         * call this instruction the origin of a NaN the vector already carried. */
        {   float _nt_mat[16], _nt_vec[4];
            for (int a = 0; a < side; a++)
                for (int b = 0; b < side; b++) _nt_mat[a * side + b] = s->v[mreg_idx(vs, side, a, b)];
            for (int k = 0; k < tn; k++) _nt_vec[k] = s->v[ti[k]];
            VFPU_NAN("vtfm", r, side, _nt_mat, side * side, _nt_vec, tn); }
#endif
        for (int i = 0; i < ins; i++) s->v[di[i]] = r[i];
        sr_vwrite(s, di + ins, r + ins, 1, s->vfpuCtrl[2]);
        eat_prefix(s); return SR_VFPU_COMPUTE;
    }
    if (op == 0x3c && sub == 4) {  /* vmscl: matrix * scalar */
        if (!sr_vfpu_pfx_none(s) && !vfpu_matrix_prefix_recorded(vd, vs, vt, n)) return SR_VFPU_OTHER;
        vfpu_vmscl(s, vd, vs, vt, n);
        eat_prefix(s); return SR_VFPU_COMPUTE;
    }
    if (op == 0x3c && sub == 7) {
        int idx = (w >> 21) & 0x1F;
        if (idx == 28) {  /* VFPUMatrix1: vmmov (0) / vmidt (3) / vmzero (6) / vmone (7) */
            int which = (w >> 16) & 0xF;
            if (which == 0) { /* vmmov */
                /* A prefix reaches only the last column, which then is a vmov of its own; T changes
                 * nothing (PSP-VFPU-PREFIX-002, .q; -003, .p and .t; pspautotests 49ed32cd
                 * prefix_consume.expected shows C000 as with none). The +0 of a negated lane from outside
                 * the width is vneg.t's, not recorded here. */
                int side = n;
                if (!sr_vfpu_pfx_none(s) && !vfpu_matrix_prefix_recorded(vd, vs, -1, side)) return SR_VFPU_OTHER;
                if (s->vfpuCtrl[0] != 0xe4u || s->vfpuCtrl[2] != 0u) {
                    float col[4];
                    for (int i = 0; i < side; i++) {
                        si[i] = (uint8_t)mreg_idx(vs, side, side - 1, i);
                        di[i] = (uint8_t)mreg_idx(vd, side, side - 1, i);
                    }
                    sr_vread(col, s, si, side, s->vfpuCtrl[0]);
                    sr_vfpu_zero_outside(col, side, s->vfpuCtrl[0], SR_VFPU_PFX_ID);
                    for (int j = 0; j < side - 1; j++)
                        for (int i = 0; i < side; i++)
                            s->v[mreg_idx(vd, side, j, i)] = s->v[mreg_idx(vs, side, j, i)];
                    sr_vwrite(s, di, col, side, s->vfpuCtrl[2]);
                    eat_prefix(s); return SR_VFPU_COMPUTE;
                }
                for (int i = 0; i < side - 1; i++)
                    for (int j = 0; j < side; j++)
                        s->v[mreg_idx(vd, side, j, i)] = s->v[mreg_idx(vs, side, j, i)];
                float row[4];
                for (int j = 0; j < side; j++) row[j] = s->v[mreg_idx(vs, side, j, side - 1)];
                for (int j = 0; j < side; j++) s->v[mreg_idx(vd, side, j, side - 1)] = row[j];
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            if (which != 3 && which != 6 && which != 7) {
                if (which > 7) return SR_VFPU_OTHER;
                /* which 1/2/4/5: vmscl alias decoded by the static emitter (codegen.py
                 * VFPUMatrix1 "which <= 7" path); scalar register number = which. */
                if (!sr_vfpu_pfx_none(s)) return SR_VFPU_OTHER; /* no record of this encoding with a prefix */
                vfpu_vmscl(s, vd, vs, which & 7, n);
                eat_prefix(s); return SR_VFPU_COMPUTE;
            }
            int side = n;
            for (int j = 0; j < side - 1; j++)
                for (int i = 0; i < side; i++) {
                    float val = which == 3 ? (i == j ? 1.0f : 0.0f) : (which == 6 ? 0.0f : 1.0f);
                    s->v[mreg_idx(vd, side, j, i)] = val;
                }
            /* The last column takes S's abs and negate bits and D, as vidt, vzero and vone do
             * (PSP-VFPU-PREFIX-002, vmidt.q; -003, vmidt.p/.t, vmzero.t/.q, vmone.p/.q; INFERRED for the rest). */
            float col[4];
            for (int i = 0; i < side; i++) di[i] = (uint8_t)mreg_idx(vd, side, side - 1, i);
            sr_vfpu_const_read(col, s, side, which == 3 ? 1u << (2 * (side - 1)) : which == 6 ? 0u : 0x55u,
                               s->vfpuCtrl[0]);
            sr_vwrite(s, di, col, side, s->vfpuCtrl[2]);
            eat_prefix(s); return SR_VFPU_COMPUTE;
        }
        if (idx == 29) {  /* vrot (PPSSPP Int_Vrot), with the vd/vs same-register overlap: the PSP
                           * writes the sine and zero lanes first and then takes the cosine of what
                           * the angle register holds (pspautotests 49ed32cd vrot.expected, recorded
                           * on a PSP, all 32 immediates at .p/.t/.q). The sine reads S as at any .s,
                           * but for the negate bit, which the immediate replaces; the cosine takes the
                           * angle as it is (prefix_consume.expected; PSP-VFPU-PREFIX-002, .q). */
            int imm = (w >> 16) & 0x1F;
            int sl = (imm >> 2) & 3, cl = imm & 3;
            uint8_t ai[1]; vreg_idx(vs, 1, ai);
            float ang = s->v[ai[0]], sa[1];
            sr_vread(sa, s, ai, 1, s->vfpuCtrl[0] & ~0x10000u);
            float sine = sr_vfpu_sin(sa[0]), cosine = sr_vfpu_cos(ang);
            if (imm & 0x10) sine = -sine;
            float d[4] = {0, 0, 0, 0};
            if (sl == cl) { for (int i = 0; i < n; i++) d[i] = sine; }
            else d[sl] = sine;
            if (((vd >> 2) & 7) == ((vs >> 2) & 7)) {
                /* dest overlaps the source matrix: if the angle register is one of the dest
                 * registers, hardware reads it back after the sine and zero lanes are written (reg
                 * numbers, not physical indices, per PPSSPP GetVectorRegs comparison) */
                uint8_t dn[4]={0};
                int mtx = (vd >> 2) & 7, col = vd & 3, row;
                if (n == 2) row = (vd >> 5) & 2;
                else if (n == 3) row = (vd >> 6) & 1;
                else row = (vd >> 5) & 2;
                int transpose = (vd >> 5) & 1;
                for (int i = 0; i < n; i++) {
                    int r = (mtx << 2);
                    if (transpose) r += ((row+i)&3) | (col<<5);
                    else r += col | (((row + i) & 3) << 5);
                    dn[i] = (uint8_t)r;
                }
                for (int i = 0; i < n; i++)
                    if (vs == dn[i]) { cosine = sr_vfpu_cos(d[i]); break; }
            }
            d[cl] = cosine;
            vreg_idx(vd, n, di);
            /* The D prefix keeps lane i's saturation in bits 2i..2i+1 and its write mask in
             * bit 8+i; both are dropped for the cosine lane (PPSSPP Int_Vrot at
             * 154d52379a3f205002aca1f729e6761b7e06dde7: PPSSPP-derived, not PSP-measured). */
            uint32_t dmask=(3u<<(2*cl))|(1u<<(8+cl));
            VFPU_NAN("vrot", d, n, &ang, 1, d, 0);
            sr_vwrite(s,di,d,n,s->vfpuCtrl[2]&~dmask);eat_prefix(s);return SR_VFPU_COMPUTE;
        }
        return SR_VFPU_OTHER;
    }
    if (op == 0x3c && sub == 5) {  /* vcrsp.t / vqmul.q (PPSSPP Int_CrossQuat) */
        /* The prefixes act on the last result lane alone: a sum over four lanes in which T keeps its
         * abs and constant bits under the form's own swizzle and signs (pspautotests 49ed32cd
         * prefix_consume.expected; PSP-VFPU-PREFIX-002). */
        const uint32_t dp = s->vfpuCtrl[2];
        float a[4], b[4], d[4], sl[4], tl[4];
        vreg_idx(vd, n, di); vreg_idx(vs, n, si); vreg_idx(vt, n, ti);
        sr_vread(a, s, si, n, SR_VFPU_PFX_ID);
        sr_vread(b, s, ti, n, SR_VFPU_PFX_ID);
        if (n == 3) {
            /* Each lane is a signed sum of products under sr_vfpu_sop, the terms codegen.py's
             * _VCRSP_TERMS emits: a subtracted term negates its first operand. The PSP writes
             * z, then y, then x, and each reads S and T from the registers as they are by then
             * (overlap_vcrsp.expected of pspautotests 49ed32cd, S; PSP-VFPU-PREFIX-003, S and T). */
            d[2] = sr_vfpu_dot4(sl, tl, s, si, s->vfpuCtrl[0], ti, sr_vfpu_vcrsp_t(s->vfpuCtrl[1]), 3);
            sr_vwrite(s, di + 2, d + 2, 1, dp);
            for (int lane = 1; lane >= 0; lane--) {
                const int p = (lane + 1) % 3, q = (lane + 2) % 3;
                const float x[2] = {s->v[si[p]], -s->v[si[q]]}, y[2] = {s->v[ti[q]], s->v[ti[p]]};
                d[lane] = sr_vfpu_sop(x, y, 2);
                s->v[di[lane]] = d[lane];
            }
        } else if (n == 4) {
            /* From w down to x, each lane written before the next one reads (PSP-VFPU-PREFIX-003). */
            static const uint8_t other[3][4] = {{3, 2, 1, 0}, {2, 3, 0, 1}, {1, 0, 3, 2}}, minus[3] = {2, 0, 1};
            d[3] = sr_vfpu_dot4(sl, tl, s, si, s->vfpuCtrl[0], ti, sr_vfpu_vqmul_t(s->vfpuCtrl[1]), 4);
            sr_vwrite(s, di + 3, d + 3, 1, dp);
            for (int lane = 2; lane >= 0; lane--) {
                float x[4], y[4];
                for (int k = 0; k < 4; k++) {
                    x[k] = k == minus[lane] ? -s->v[si[k]] : s->v[si[k]];
                    y[k] = s->v[ti[other[lane][k]]];
                }
                d[lane] = sr_vfpu_sop(x, y, 4);
                s->v[di[lane]] = d[lane];
            }
        } else {
            return SR_VFPU_OTHER;
        }
        VFPU_NAN(n == 3 ? "vcrsp.t" : "vqmul.q", d, n, a, n, b, n);
        eat_prefix(s); return SR_VFPU_COMPUTE;
    }

    return SR_VFPU_OTHER;
}
