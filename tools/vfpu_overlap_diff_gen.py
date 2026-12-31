#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Generate the overlap-differential cases header for vfpu_interp_selftest.c.

Produces a header containing:
  - OVERLAP_DIFF_NCASES count
  - overlap_diff_cases[] table (instruction word + name)
  - overlap_diff_run_codegen() switch dispatcher

Every body is emitted by the production codegen path (tools/codegen.py
vfpu_effect), so the header stays in sync with the current emitter.
"""

from __future__ import annotations

import random
import sys
from functools import lru_cache
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import codegen
import vfpu_coverage_report
from vfpu_synth_gen import _decode_size_independent, _encode, _encode_sub21


def _bin_word(op6: int, sub: int, size: int, vd: int, vs: int, vt: int) -> int:
    """A word with the 3-bit suboperation at bits 25:23; size is 1..4 (S/P/T/Q)."""
    return int(_encode(op6, sub, vt, vs, vd, size - 1))


def _vv2_word(optype: int, size: int, vd: int, vs: int) -> int:
    """A VFPU4 unary-group word (vsin.s, vrexp2.s, ...): optype in bits 16..20."""
    return int(_encode(0x34, 0, optype & 0x1F, vs, vd, size - 1))


def _matrix1_word(which: int, size: int, vd: int, vs: int) -> int:
    return int(_encode_sub21(0x3C, 28, which & 0xF, vs, vd, size - 1))


# One word per supported census row that had no differential evidence before this list
# (tools/vfpu_coverage_report.py credits a row when any of its words is in this set).
CENSUS_GAP_WORDS: tuple[int, ...] = (
    # major 0x1B: vcmp, vscmp at other vector registers/widths
    0x6C01810F, 0x6C01818F, 0x6C050101, 0x6C05010F, 0x6C058181, 0x6C0800FF,
    0x6C170181, 0x6C3F8101, 0x6E800000, 0x6E808001, 0x6E808090, 0x6E810190,
    # major 0x3C: matrix forms (vmmul/vtfm/vcrsp/vmmov/vmidt/vmzero/vmone/vrot...)
    0xF0000000, 0xF0800000, 0xF1000000, 0xF1800000, 0xF2000000, 0xF3800000,
    0xF3810000, 0xF3830000, 0xF3A0000F, 0xF3A00000, 0xF3A1008F, 0xF3A1800F,
    0xF3A181FF, 0xF3A30080, 0xF3A48000, 0xF3AA0080, 0xF3AB8181, 0xF3B0008F,
    0xF3B00000, 0xF3B0007F, 0xF3B0807F, 0xF3B100FF, 0xF3B18010, 0xF3B28090,
    0xF3B5808F, 0xF3B58000, 0xF3B68080, 0xF3B90080, 0xF3BB8101, 0xF3BF7FFF,
    0xF3BFFFFF,
)


# The probe words of the vfpu-wide-dot-matrix read (PSP-VFPU-WIDEDOT-001), by the name check_vfpu_wide_dot_measured() looks up.
WIDE_DOT_WORDS: tuple[tuple[str, int], ...] = (
    ("vdot-p", 0x64810088), ("vdot-q", 0x64818088), ("vhdp-q", 0x66018088),
    ("vcrsp-t", 0xF2818008), ("vqmul-q", 0xF2818088), ("vtfm-q", 0xF1808488),
    ("vhtfm-q", 0xF1808408), ("vmmul-q", 0xF0008488), ("vmmul-qt", 0xF000A488),
    ("vmzero-q", 0xF3868088), ("vmidt-q", 0xF3838088),
    ("vmone-q", 0xF3878088), ("vmmov-q", 0xF3808488), ("vrot-q", 0xF3A48088),
)


# The vfim.s immediates whose PSP words check_vfim_measured() pins: the 14 halves of
# pspautotests e37443a6 tests/cpu/vfpu/vfim.expected, then the 8 of PSP-VFPU-PREFIX-001.
VFIM_HALVES: tuple[int, ...] = (
    0x0000, 0x8000, 0x0001, 0x0090, 0x03FF, 0x8090, 0x0400, 0x3C00, 0x7BFF, 0x7C00, 0xFC00,
    0x7C01, 0x7E00, 0xFDFF,
)
VFIM_PREFIX_HALVES: tuple[int, ...] = (0x0000, 0x3C00, 0xC000, 0x7C00, 0x7C01, 0x8000, 0x0400, 0x7BFF)


# The words check_pspautotests_prefixes() runs through both lanes: every directly emitted
# instruction of its rows (pspautotests 49ed32cd tests/cpu/vfpu, recorded on a PSP, issue #5706).
PREFIX_RECORDED_WORDS: tuple[int, ...] = (
    0x60050400, 0x60050480, 0x60058400, 0x60058480, 0x60858480, 0x61050400, 0x63858480, 0x64058480, 0x64858480,
    0x64880400, 0x64880480, 0x64888400, 0x64888480, 0x65058480, 0x66058480, 0x66088400, 0x66858400, 0x67080480,
    0x6C058482, 0x6D058480, 0x6D858480, 0x6F058480, 0x6F858480, 0xD0008480, 0xD0018480, 0xD0028480, 0xD0038080,
    0xD0048480, 0xD0058480, 0xD0068080, 0xD0078080, 0xD0100400, 0xD0100480, 0xD0108400, 0xD0108480, 0xD0118480,
    0xD0128480, 0xD0138480, 0xD0148480, 0xD0158480, 0xD0168480, 0xD0178480, 0xD0188480, 0xD01A8480, 0xD01C8480,
    0xD0330480, 0xD0380400, 0xD03A0480, 0xD03B0480, 0xD03C8480, 0xD03D8480, 0xD03E8480, 0xD03F8480, 0xD0448480,
    0xD0450480, 0xD0698080, 0xD2028480, 0xD2208480, 0xD2808480, 0xD30A0400, 0xF004A480, 0xF1058400, 0xF1858400,
    0xF1858480, 0xF2058480, 0xF2848000, 0xF2848040, 0xF284C000, 0xF2858400, 0xF2858480, 0xF3808480, 0xF3838080,
    0xF3868080, 0xF3A00080, 0xF3A02080, 0xF3A08000, 0xF3A08080, 0xF3A08480, 0xF3A0A000, 0xF3A0A080, 0xF3A0C000,
    0xF3A0C080, 0xF3A0E080, 0xF3A40080, 0xF3A42080, 0xF3A48000, 0xF3A48080, 0xF3A4A000, 0xF3A4A080, 0xF3A4C000,
    0xF3A4C080, 0xF3A4E080, 0xF3A50080, 0xF3A52080, 0xF3A58000, 0xF3A58080, 0xF3A5A000, 0xF3A5A080, 0xF3A5C000,
    0xF3A5C080, 0xF3A5E080, 0xF3AA0080, 0xF3AA2080, 0xF3AA8000, 0xF3AA8080, 0xF3AAA000, 0xF3AAA080, 0xF3AAC000,
    0xF3AAC080, 0xF3AAE080, 0xF3B20080, 0xF3B22080, 0xF3B28000, 0xF3B28080, 0xF3B2A000, 0xF3B2A080, 0xF3B2C000,
    0xF3B2C080, 0xF3B2E080, 0xF3B70080, 0xF3B72080, 0xF3B78000, 0xF3B78080, 0xF3B7A000, 0xF3B7A080, 0xF3B7C000,
    0xF3B7C080, 0xF3B7E080, 0xD0360400, 0xD0370400,
)


# The words of check_vfpu_prefix_forms_measured() with a direct path (PSP-VFPU-PREFIX-002, then -003). A prefix can
# route to the interpreter.
PREFIX_FORM_WORDS: tuple[int, ...] = (
    0x61010008, 0x63818088, 0x65018088, 0x66018088, 0x66818008, 0x67010088, 0x6E818088, 0x6F018088, 0x6F818088,
    0xD0108088, 0xD0188088, 0xD01C8088, 0xD0210008, 0xD0220008, 0xD0330008, 0xD0330088, 0xD0380008, 0xD03A0008,
    0xD03A0088, 0xD03B0008, 0xD03B0088, 0xD03C8088, 0xD03D8088, 0xD03E0088, 0xD03E8088, 0xD03F0088, 0xD03F8088,
    0xD0440088, 0xD0448088, 0xD0450008, 0xD0450088, 0xD2258088, 0xD2838088, 0xD2A18088, 0xD2A68088, 0xD3800008,
    0xF004A088, 0xF1848008, 0xF1848088, 0xF2048088, 0xF2818008, 0xF2818088, 0xF3808088, 0xF3838088, 0xF3A48088,
    0x63818008, 0x64810088, 0x64818008, 0x65018008, 0x66010088, 0x66018008, 0x67018008, 0x67018088,
    0x6D018008, 0x6D818008, 0x6E818008, 0x6F018008, 0x6F818008, 0xD0008008, 0xD0018008, 0xD0028008, 0xD0030088,
    0xD0038088, 0xD0048008, 0xD0058008, 0xD0068088, 0xD0078088, 0xD0100088, 0xD0108008, 0xD0188008, 0xD01A8088,
    0xD01C8008, 0xD0230008, 0xD0448008, 0xD0628008, 0xD0628088, 0xD2258008, 0xD2838008, 0xD2A18008, 0xD2A68008,
    0xF0042088, 0xF004A008, 0xF0840008, 0xF0840088, 0xF1040088, 0xF1048008, 0xF2040088, 0xF2048008, 0xF2818000,
    0xF2818001, 0xF2818080, 0xF2818081, 0xF3800088, 0xF3808008, 0xF3830088, 0xF3838008, 0xF3868008, 0xF3868088,
    0xF3870088, 0xF3878088, 0xF3A10088, 0xF3A68008,
)


# These forms have no direct path. Exercise the generated dispatch and its named stops too.
PREFIX_ROUTED_WORDS = (
    0xD0200000, 0xD0218088, 0xD0228088, 0xD0238088, 0xD0320088, 0xD0328088, 0xD0390008, 0xD0408088,
    0xD0418088, 0xD0420088, 0xD0428088, 0xD0438088, 0xD0460088, 0xD0468008, 0xD0468088, 0xD0470088,
    0xD0478008, 0xD0478088, 0xD0488088, 0xD0498088, 0xD04A8088, 0xD0598088, 0xD05A8088, 0xD05B8088,
    0xD0210088, 0xD0218008, 0xD0220088, 0xD0228008, 0xD04A0088, 0xD04A8008,
)


# The directly emitted words of the prefix rule checks, in vfpu_interp_selftest.c:
# check_lane_past_width_is_zero() at .s, .p and .t, a matrix form from .p on, and
# check_prefix_constants_a_form_selects() at every width, the scalar of vscl and vmscl in each row.
_RULE_SIZES = (0, 0x80, 0x8000, 0x8080)
PREFIX_RULE_WORDS: tuple[int, ...] = tuple(sorted({
    *(base | size for size in _RULE_SIZES[:3] for base in (
        0x60840008, 0x64040008, 0x65040008, 0x6D040008, 0x6D840008, 0x6E840008, 0x6F040008, 0x6F840008, 0xD0000008,
        0xD0010008, 0xD0020008, 0xD0040008, 0xD0050008, 0xD2A10008, 0xD2A60008, 0xD2A90008, 0xD2AE0008)),
    *(base | size for size in _RULE_SIZES[1:3] for base in (0xF2040008, 0xF3800008)),
    *(0xD0010008 | size for size in _RULE_SIZES),
    *(0x65040008 | row << 21 | size for size in _RULE_SIZES for row in range(4)),
    *(0xF2040008 | row << 21 | size for size in _RULE_SIZES[1:] for row in range(4)),
    0xF1048008,
}))


# Canonical words of #326's residual rows. A zero base cannot reach PSP RAM.
ZERO_BASE = (
    0xC8000000, 0xC801810F, 0xC805010F, 0xC8050101, 0xC8058181, 0xC80A8010,
    0xD8000000, 0xD801810F, 0xD8050101, 0xE8000000, 0xE801810F, 0xE805010F,
    0xE8050101, 0xE8058181, 0xE80A8010, 0xF8000000, 0xF801810F, 0xF8050101,
)
REFUSED = (0x486200FF, 0x48E000FF, 0x6101807F, 0x61018180, 0x610700FF, 0x66800000,
           0x66808090, 0x66810190, 0x67000000, 0xFC000000, 0xFFFFFFFF)
BARRIERS = (0xFFFF0000, 0xFFFF0320, 0xFFFF040D)
ROUTED = (0xD04A0000, 0xD04A80FF, 0xD0598090)


def census_gap_size(word: int) -> int:
    """Vector size 1..4 from bit 7 (low) and bit 15 (high)."""
    return int(_decode_size_independent(word))


def build_cases() -> tuple[list[tuple[int, str, int]], int, tuple[int, int]]:
    cases: list[tuple[int, str, int]] = []

    # vhdp.t (op 0x19 sub 4 size 3): destination overlaps sources
    cases.append((_bin_word(0x19, 4, 3, 0x20, 0x20, 0x00), "vhdp-t-partial-overlap", 5))

    # vhdp.t disjoint control
    cases.append((_bin_word(0x19, 4, 3, 0x10, 0x20, 0x00), "vhdp-t-disjoint", 5))

    # vhdp.t signed-zero corpus: keep the source vectors disjoint so the
    # first product can be -0. The explicit zero accumulator in the repaired
    # emitter then has an observable result under the host's IEEE add rules;
    # the historical chained expression does not.
    exotic_index = len(cases)
    cases.append((_bin_word(0x19, 4, 3, 0x08, 0x00, 0x04), "vhdp-t-signed-zero", 5))

    # The PSP-VFPU-CMP-001 probe words: vscmp.s / vsge.s / vslt.s S002, S000, S001
    # (VFPU3 sub 5/6/7, vd=0x40, vs=0x00, vt=0x20). check_vfpu_compare_measured_words()
    # finds them by name and pins both lanes to the 45 words a PSP-3000 returned.
    for sub, op in ((5, "vscmp"), (6, "vsge"), (7, "vslt")):
        cases.append((_bin_word(0x1B, sub, 1, 0x40, 0x00, 0x20), f"{op}-s-measured", 1))

    # The PSP-HLE-ISSUES-001 probe words (tests/fixtures/psp_oracle/probe_hle_issues.c, issue #326):
    # vscmp.s/.p/.t/.q C200, C000, C100 and vscmp.q C200, C000, C000.
    # check_vscmp_hle_issues_cells() finds them by name and runs the probe's operand sets.
    for w, suffix, size in ((0x6E840008, "s", 1), (0x6E840088, "p", 2), (0x6E848008, "t", 3),
                            (0x6E848088, "q", 4), (0x6E808088, "q-same", 4)):
        cases.append((w, f"vscmp-{suffix}-issues", size))

    # The PSP-VFPU-TRANSCENDENTAL-001 probe word for vrexp2.s S002, S000 (optype 28).
    # check_vrexp2_measured_words() finds it by name and pins both lanes to the 63 words a
    # PSP-3000 returned.
    cases.append((_vv2_word(28, 1, 0x40, 0x00), "vrexp2-s-measured", 1))

    # vcmp.q C000 against C010, all 16 conditions (PSP-VFPU-CCCMOV-001, probe case vfpu-cc-cmov, PSP-3000,
    # 2026-11-08, issue #326):
    # check_vcmp_denormal_operands() finds them by name and pins both lanes to the CC the
    # PSP read back for the signed-zero and denormal operand set.
    for cond in range(16):
        cases.append((_bin_word(0x1B, 0, 4, cond, 0x00, 0x01), f"vcmp-q-c{cond:02d}-measured", 4))

    # vus2i / vs2i .s and .p (PSP-VFPU-VUS2I-001, issue #326, probe case vfpu-vus2i, PSP-3000, 2026-11-08):
    # check_vus2i_vs2i_measured_words() finds them by name and pins both lanes to the words
    # the PSP returned for twelve source words.
    for name, word in (("vus2i-s-measured", 0xD03A0008), ("vus2i-p-measured", 0xD03A0088),
                       ("vs2i-s-measured", 0xD03B0008), ("vs2i-p-measured", 0xD03B0088)):
        cases.append((word, name, 1 if name.endswith("-s-measured") else 2))

    # vrndi.s (issue #326): the PSP-HLE-ISSUES-001 probe word vrndi.s S000, and the same draw
    # into S323 (vd=0x6E) so the destination decode is exercised off lane 0.
    # check_vrndi_rule_cells() finds them by name and steps both lanes from the probe's states.
    cases.append((0xD0210000, "vrndi-s-issues", 1))
    cases.append((0xD021006E, "vrndi-s-s323", 1))

    # Write each VFPU control with mtvc $a1, then read it through mfvc $a2 in the selftest.
    for ctrl in range(128, 144):
        cases.append(((0x12 << 26) | (7 << 21) | (5 << 16) | ctrl, f"mtvc-ctrl-{ctrl}", 1))
        cases.append(((0x12 << 26) | (3 << 21) | (6 << 16) | ctrl, f"mfvc-ctrl-{ctrl}", 1))
    cases.append(((0x12 << 26) | (7 << 21) | 136, "mtvc-zero-rcx0", 1))
    cases.append(((0x12 << 26) | (3 << 21) | 136, "mfvc-zero-rcx0", 1))

    # PSP-VFPU-FORMS-001 (issue #326): the vfpu-forms probe words (probe_hle_issues.c).
    # check_vfpu_forms_measured() finds them by name and pins both lanes to the measured
    # words: vh2f.s C200, S000; vh2f.p C200, C000 and in place; vuc2i.s C200, S000;
    # vsocp.s/.p into C200; vwbn.s S200, S000 at the eight measured exponents; and
    # vrndf1.s / vrndf2.s S000.
    cases.append((0xD0330008, "h2f-s-forms", 1))
    cases.append((0xD0330088, "h2f-p-forms", 2))
    cases.append((0xD0330080, "h2f-p-inplace", 2))
    cases.append((0xD0380008, "uc2i-s-forms", 1))
    cases.append((0xD0450008, "socp-s-forms", 1))
    cases.append((0xD0450088, "socp-p-forms", 2))
    for e in (0x00, 0x01, 0x7E, 0x7F, 0x80, 0x96, 0xFE, 0xFF):
        cases.append((0xD3000008 | (e << 16), f"wbn-s-{e:02x}", 1))
    cases.append((0xD0220000, "rndf1-s-forms", 1))
    cases.append((0xD0230000, "rndf2-s-forms", 1))

    # Words pspautotests e37443a6 recorded on a PSP for forms both lanes refused before:
    # vdet.p S000, C100, C200 and S000, C000, C100, vdet.t/.q S000, C100, C200, vsbn.s S010,
    # S000, S100 and the vuc2i word with .q size bits (vuc2i C010, S000).
    # check_pspautotests_vdet(), _vsbn() and _byte_unpack_sizes() find them by name.
    cases.append((0x67080480, "vdet-p-recorded", 2))
    cases.append((0x67040080, "vdet-p-overlap", 2))
    cases.append((0x67088400, "vdet-t-recorded", 3))
    cases.append((0x67088480, "vdet-q-recorded", 4))
    cases.append((0x61040001, "vsbn-s-recorded", 1))
    cases.append((0xD0388081, "uc2i-q-recorded", 4))

    # vf2in/vf2iz/vf2iu/vf2id.s at scale 0 (PSP-VFPU-CONVERT-001, probe case vfpu-convert, PSP-3000,
    # 2026-11-08): check_vf2i_measured_cells() finds them by name and runs the measured denormal and
    # NaN cells through both lanes. Physical source v[0], destination v[4].
    for mode, name in enumerate(("vf2in", "vf2iz", "vf2iu", "vf2id")):
        cases.append((0xD2000001 | (mode << 21), f"{name}-s-measured", 1))

    # vmscl.t (op 0x3C sub 4 size 3): scalar inside destination matrix
    cases.append((_bin_word(0x3C, 4, 3, 0x20, 0x20, 0x00), "vmscl-t-scalar-in-dest", 2))

    # vmscl.t disjoint control
    cases.append((_bin_word(0x3C, 4, 3, 0x10, 0x20, 0x00), "vmscl-t-disjoint", 2))

    # vmscl alias (Matrix1 which=1) with scalar inside destination
    cases.append((_matrix1_word(1, 3, 0x20, 0x20), "vmscl-alias-scalar-in-dest", 2))

    # vmscl alias disjoint control
    cases.append((_matrix1_word(1, 3, 0x10, 0x20), "vmscl-alias-disjoint", 2))

    # VFPU3 compare family (major 0x1B sub 5/6/7: vscmp, vsge, vslt) at every width
    # (single, pair, triple, quad), issue #326. Destination is matrix 0, sources
    # matrix 1 and 2, rows 0..n-1, so no lane is read and written by one word.
    # check_vfpu3_compare_parity() drives this range with its own operand corpus.
    cmp_first = len(cases)
    for sub, op in ((5, "vscmp"), (6, "vsge"), (7, "vslt")):
        for size, suffix in ((1, "s"), (2, "p"), (3, "t"), (4, "q")):
            cases.append((_bin_word(0x1B, sub, size, 0x00, 0x04, 0x08), f"{op}-{suffix}", size))
    cmp_range = (cmp_first, len(cases) - cmp_first)

    # vadd/vsub/vmul/vdiv/vscl/vmin/vmax at .s and .q (PSP-VFPU-BASICARITH-001, issue #326, probe case
    # vfpu-basic-arith, PSP-3000, 2026-11-08): check_vfpu_basic_arith_measured() finds them by name and runs the
    # 20 x 20 operand grid through both lanes. Destination matrix 0, sources matrices 1 and 2.
    for opname, op6, sub in (("vadd", 0x18, 0), ("vsub", 0x18, 1), ("vmul", 0x19, 0),
                             ("vdiv", 0x18, 7), ("vscl", 0x19, 2), ("vmin", 0x1B, 2),
                             ("vmax", 0x1B, 3)):
        for size, suffix in ((1, "s"), (4, "q")):
            cases.append((_bin_word(op6, sub, size, 0x00, 0x04, 0x08), f"arith-{opname}-{suffix}", size))

    # vmscl.q at its probe registers (PSP-VFPU-WIDEDOT-001 and vfpu-round-sep, issue #326, PSP-3000):
    # check_vmscl_measured() finds it by name. A vmscl lane is a vmul lane.
    cases.append((0xF2018488, "arith-vmscl-q", 4))

    # vmov/vabs/vneg/vidt/vzero/vone at .s, .p and .q, same probe: bitwise copies and the constant
    # fills, which write only the lanes of the width. Destination matrix 0, source matrix 1.
    for opname, optype in (("vmov", 0), ("vabs", 1), ("vneg", 2), ("vidt", 3), ("vzero", 6),
                           ("vone", 7)):
        for size, suffix in ((1, "s"), (2, "p"), (4, "q")):
            cases.append((_vv2_word(optype, size, 0x00, 0x04), f"arith-{opname}-{suffix}", size))

    # Dot, cross, quaternion and matrix forms (PSP-VFPU-WIDEDOT-001, issue #326, probe case
    # vfpu-wide-dot-matrix, PSP-3000, 2026-11-08): check_vfpu_wide_dot_measured() finds each
    # word by name and runs the console's cells through both lanes. The registers are the
    # probe's: vectors at columns 0 and 1 of matrix 0, the matrix operand at matrix 1, the
    # destination at matrix 2.
    for name, word in WIDE_DOT_WORDS:
        cases.append((word, f"wide-{name}", census_gap_size(word)))

    # Finite pair-sized multiply with disjoint banks and asymmetric columns.
    cases.append((_bin_word(0x3C, 0, 2, 0x00, 0x04, 0x08), "vmmul-p-asymmetric", 2))

    # vocp.s S200, S000, vocp.q C200, C000 and vcrs.t C200, C000, C010 at the probe words of
    # PSP-VFPU-WIDEROPS-001 (PSP-3000, 2026-11-10, issue #326); vfim.s S000 with each half of
    # pspautotests e37443a6 tests/cpu/vfpu/vfim.expected and vfim.s S200 with each half of
    # PSP-VFPU-PREFIX-001. check_vocp_vcrs_measured() and check_vfim_measured() find them by name.
    cases.append((0xD0440008, "wo-vocp-s", 1))
    cases.append((0xD0448088, "wo-vocp-q", 4))
    cases.append((0x66818008, "wo-vcrs-t", 3))
    for half in VFIM_HALVES:
        cases.append((0xDF800000 | half, f"vfim-s000-{half:04x}", 1))
    for half in VFIM_PREFIX_HALVES:
        cases.append((0xDF880000 | half, f"vfim-s200-{half:04x}", 1))

    # Census-gap forms (issue #326): supported VFPU3 compare/min/max and VFPU6 matrix forms
    # that the synthetic fuzz corpus (minimal registers) does not reach. Each is one
    # representative word of a census row, taken from the census itself; check_overlap_diff()
    # runs the generated body and sr_vfpu_interp on the same state and compares every v[] lane
    # and vfpuCtrl[]. This is an AOT/interpreter cross-check, not PSP evidence.
    for w in CENSUS_GAP_WORDS:
        cases.append((w, f"census-{w:08x}", census_gap_size(w)))

    for w in PREFIX_RECORDED_WORDS:
        cases.append((w, f"prefix-{w:08x}", census_gap_size(w)))
    for w in PREFIX_FORM_WORDS:
        cases.append((w, f"prefix-form-{w:08x}", census_gap_size(w)))
    for w in PREFIX_RULE_WORDS:
        cases.append((w, f"prefix-rule-{w:08x}", census_gap_size(w)))

    # Finite distinct-bank inputs, split encodings and nonzero destination lanes.
    cases.extend((
        (0xD2A50884, "vcmovt-p-cc5-set", 2),
        (0xD2A50884, "vcmovt-p-cc5-clear", 2),
        # vcmov with condition 7: check_vcmov_condition_seven() finds these by name.
        (0xD2A70004, "vcmovt-s-cc7", 1),
        (0xD2A70481, "vcmovt-p-cc7", 2),
        (0xD2A78480, "vcmovt-q-cc7", 4),
        (0xD2AF8480, "vcmovf-q-cc7", 4),
        (0xD2BF8480, "vcmovf-q-cc7-bit20", 4),
        (0xD2BF8400, "vcmovf-t-cc7-bit20", 3),
        (_vv2_word(6, 4, 4, 0), "vzero-q-masked", 4),
        (_vv2_word(7, 4, 4, 0), "vone-q-masked", 4),
        (_vv2_word(3, 4, 2, 0), "vidt-q-lane2", 4),
        (0xF3A405A4, "vrot-p-transposed-sine-alias", 2),
        (0xF3A00020, "vrot-s-beside-the-angle", 1),
        (0xF3A02121, "vrot-s-on-the-angle", 1),
        (0xD03D8883, "vi2c-q-byte-order", 4),
        (0xD03E8884, "vi2us-q-clamp", 4),
        (0xD03F8884, "vi2s-q-two-words", 4),
        (_bin_word(0x3C, 4, 2, 4, 8, 12), "vmscl-p-split-encoding", 2),
        (_matrix1_word(0, 2, 4, 8), "vmmov-p-split-encoding", 2),
    ))
    for mode, name in enumerate(("vf2in", "vf2iz", "vf2iu", "vf2id")):
        word = (0x34 << 26) | ((0x10 + mode) << 21) | (7 << 16) | (8 << 8) | 4
        cases.append((word, f"{name}-s-scale7-positive", 1))
        cases.append((word, f"{name}-s-scale7-negative", 1))

    # Exclude unconditional fallbacks. Cells that call sr_vfpu_prefixed check routing.
    for w, name, _ in cases:
        body, _, _ = codegen.vfpu_effect(0x08900000, w)
        if "sr_vfpu_interp" in body:
            raise AssertionError(f"overlap diff word 0x{w:08x} ({name}) falls back to sr_vfpu_interp")

    return cases, exotic_index, cmp_range


# Alias and edge-value sweep (issue #326). Every census row that the AOT emits directly and
# the interpreter supports is a form. Enumerate the register pool and keep one instance
# per observed physical overlap signature (after the instruction-form sweep idea in the #326 prior-art
# note: registers are renamed by first appearance, so "vd == vs" and "vd, vs disjoint" are
# different forms). check_alias_edge_sweep() runs every instance on seeded states that mix
# edge values into the lanes and draw the S, T and D prefixes.
SWEEP_ADDR = 0x08900000
SWEEP_FIELDS = (("d", 0), ("s", 8), ("t", 16))
# Sample registers from the same matrix with another column,
# row offset or the transpose bit, and other matrices for disjoint operands.
SWEEP_POOL = (0x00, 0x01, 0x02, 0x03, 0x20, 0x21, 0x40, 0x41, 0x60, 0x63, 0x04, 0x24, 0x08, 0x48, 0x1C)
# Memory needs a guest address. The three barriers have no register operands.
# check_quad_memops and check_census_boundaries cover these separately.
SWEEP_EXCLUDED_OPS = frozenset(vfpu_coverage_report.MEMORY_OPS | {0x3F})
SWEEP_CHUNK = 64


def _with_field(word: int, shift: int, value: int) -> int:
    return (word & ~(0x7F << shift)) | ((value & 0x7F) << shift)


def _direct_body(word: int) -> str | None:
    """The production AOT body for a word, or None when it is not emitted directly."""
    try:
        body, _, _ = codegen.vfpu_effect(SWEEP_ADDR, word)
    except codegen.Unsupported:
        return None
    return None if "sr_vfpu_interp" in body else body


def _operand_lanes(word: int) -> dict[str, set[int]]:
    """Physical register footprints before prefixes. Selectors and immediates are not registers."""
    op, sub, sel = word >> 26, (word >> 23) & 7, word >> 16
    n = codegen.vec_size(word)
    d, s, t = (word >> shift & 127 for _, shift in SWEEP_FIELDS)

    def vec(reg: int, width: int) -> set[int]:
        return set(codegen.vreg_indices(reg, width))

    def matrix(reg: int, side: int) -> set[int]:
        return {codegen.mreg_index(reg, side, j, i) for j in range(side) for i in range(side)}

    if op in (0x12, 0x37):  # COP2 and immediates have at most one VFPU register.
        return {}
    if op == 0x34:
        if sel in (0xD003, 0xD006, 0xD007, 0xD021, 0xD022, 0xD023) or word >> 21 == 0x683:
            return {}  # constants and random draws
        if sel in (0xD033, 0xD03A, 0xD03B, 0xD045):  # widen, or emit a pair per input
            width = min(n, 2)
            source = codegen.vreg_indices(s, n if sel == 0xD03B else width)
            return {"d": vec(d, 2 * width), "s": set(source[:width])}
        if sel in (0xD038, 0xD039):
            return {"d": vec(d, 4), "s": vec(s, 1)}
        if 0xD03C <= sel <= 0xD03F:
            width = 1 if sel < 0xD03E else (n + 1) // 2
            return {"d": vec(d, width), "s": vec(s, 4)}
        return {"d": vec(d, n), "s": vec(s, n)}
    if op == 0x3C:
        if sub in (1, 2, 3):  # vtfm and vhtfm
            side = sub + 1
            rows = set(range(min(n, side))) | {sub}
            return {"d": vec(d, side), "t": set(codegen.vreg_indices(t, side)[:n]),
                    "s": {codegen.mreg_index(s, side, j, i) for j in range(side) for i in rows}}
        if word >> 21 == 0x79D:  # vrot
            return {"d": vec(d, n), "s": vec(s, 1)}
        if sub in (0, 4, 7):
            matrices = {"d": matrix(d, n), "s": matrix(s, n)}
            if sub == 7 and (t & 15) in (3, 6, 7):
                return {}
            if sub == 0:
                matrices["t"] = matrix(t, n)
            elif sub == 4 or t & 15:
                matrices["t"] = vec(t if sub == 4 else t & 7, 1)
            return matrices
    if op == 0x1B and sub == 0:  # vcmp writes CC
        return {"s": vec(s, n), "t": vec(t, n)}
    scalar_d = op == 0x19 and sub in (1, 4, 6)  # vdot, vhdp, vdet
    scalar_t = op == 0x19 and sub == 2  # vscl
    return {"d": vec(d, 1 if scalar_d else n), "s": vec(s, n), "t": vec(t, 1 if scalar_t else n)}


def alias_signature(word: int) -> str:
    lanes = _operand_lanes(word)
    parts = []
    for x, y in (("d", "s"), ("d", "t"), ("s", "t")):
        if x in lanes and y in lanes:
            relation = "=" if lanes[x] == lanes[y] else "~" if lanes[x] & lanes[y] else "|"
            parts.append(f"{x}{relation}{y}")
    return ",".join(parts) if parts else "as-encoded"


@lru_cache(maxsize=1)
def build_sweep_cases() -> tuple[tuple[str, ...], tuple[tuple[int, int, str], ...]]:
    """(form ids, cases); a case is (word, form index, alias signature)."""
    forms = [form for form in vfpu_coverage_report.supported_direct_forms()
             if form[1][0] not in SWEEP_EXCLUDED_OPS]
    candidates: list[tuple[int, int, str]] = []
    for index, (_, _, words) in enumerate(forms):
        rep = words[0]
        body = _direct_body(rep)
        if body is None:
            raise AssertionError(f"sweep form word 0x{rep:08x} is not emitted directly")
        structure = vfpu_coverage_report._aot_structure(body)
        lanes = _operand_lanes(rep)
        # The alternate vmscl encoding fixes the scalar in the operation selector.
        active = [(name, shift) for name, shift in SWEEP_FIELDS if name in lanes
                  and not (name == "t" and rep >> 21 == 0x79C)]
        encoded = alias_signature(rep)
        candidates.append((rep, index, encoded))
        for word in vfpu_coverage_report.PREFIX_REST:
            if word in words:
                candidates.append((word, index, alias_signature(word)))
        if not active:
            continue
        combos: list[tuple[int, ...]] = [()]
        for _ in active:
            combos = [c + (v,) for c in combos for v in SWEEP_POOL]
        random.Random(rep).shuffle(combos)
        seen = {encoded}
        for combo in combos:
            word = rep
            for (_, shift), value in zip(active, combo, strict=True):
                word = _with_field(word, shift, value)
            signature = alias_signature(word)
            if signature in seen:
                continue
            other = _direct_body(word)
            if other is None or vfpu_coverage_report._aot_structure(other) != structure:
                continue
            seen.add(signature)
            candidates.append((word, index, signature))
    # Keep a variant only when the census puts it in the same row as its form.
    keys = {int(str(record["word"])): vfpu_coverage_report.row_key(record)
            for record in vfpu_coverage_report.classify_words(w for w, _, _ in candidates)}
    cases: list[tuple[int, int, str]] = []
    done: set[int] = set()
    for word, index, signature in candidates:
        if keys[word] == forms[index][1] and word not in done:
            done.add(word)
            cases.append((word, index, signature))
    return tuple(form[0] for form in forms), tuple(cases)


@lru_cache(maxsize=1)
def sweep_words() -> frozenset[int]:
    """Words vfpu_interp_selftest runs through check_alias_edge_sweep (computed once; the
    coverage census looks every record up here)."""
    return frozenset(word for word, _, _ in build_sweep_cases()[1])


# The sweep's own mutant: a generator that runs vadd twice, re-reading its sources after
# committing the destination. Only the instances whose destination overlaps a source can see
# the difference, so check_alias_edge_sweep() requires exactly those to mismatch.
_MUTANT_HEAD = "{ float _s[4],_t[4],_d[4]; "
_MUTANT_TAIL = "s->vfpuCtrl[0]=0xe4u;"
_MUTANT_MARK = "_d[_i]=sr_vfpu_add(_s[_i],_t[_i]);"


def mutant_body(body: str) -> str | None:
    if not body.startswith(_MUTANT_HEAD) or _MUTANT_MARK not in body or _MUTANT_TAIL not in body:
        return None
    tail = body.index(_MUTANT_TAIL)
    core = body[len(_MUTANT_HEAD):tail]
    return _MUTANT_HEAD + core + core + body[tail:]


def _sweep_lines(forms: tuple[str, ...], cases: tuple[tuple[int, int, str], ...]) -> list[str]:
    # One emitted body per case, shared by the switch and the mutant search.
    bodies = [_direct_body(w) for w, _, _ in cases]
    out = [f"#define SWEEP_NFORMS {len(forms)}", f"#define SWEEP_NCASES {len(cases)}", ""]
    out.append("static const char *const sweep_forms[SWEEP_NFORMS] = {")
    out.extend(f'    "{form}",' for form in forms)
    out.append("};")
    out.append("")
    out.append("static const struct { uint32_t w; uint16_t form; const char *alias; } "
               "sweep_cases[SWEEP_NCASES] = {")
    out.extend(f'    {{0x{w:08x}u, {index}, "{signature}"}},' for w, index, signature in cases)
    out.append("};")
    out.append("")
    # A body that stops at a fail-closed boundary (a prefix or width without a recorded rule)
    # calls sr_unimplemented and returns. Inside the sweep that stop is a result to compare
    # with the interpreter's SR_VFPU_OTHER, so it is recorded and its log line dropped.
    out.append("static int sweep_stopped;")
    out.append("static void sweep_unimplemented(uint32_t pc, const char *why) "
               "{ (void)pc; (void)why; sweep_stopped = 1; }")
    out.append("static int sweep_log(FILE *f, const char *fmt, ...) { (void)f; (void)fmt; return 0; }")
    out.append("#define sr_unimplemented sweep_unimplemented")
    out.append("#define fprintf sweep_log")
    words = ZERO_BASE + REFUSED + BARRIERS + ROUTED
    out.append("static const uint32_t residual_words[] = {" + ", ".join(f"0x{w:08x}u" for w in words) + "};")
    out.extend(["static void residual_run(CpuState *s, uint32_t w) {",
                "    sweep_stopped = 0;", "    switch (w) {"])
    # The mutant writes to a spare bank. Every read then sees the original operands.
    snapshots = tuple(w | 0x10 for w in vfpu_coverage_report.ORDER_WORDS)
    for w in words + vfpu_coverage_report.PREFIX_REST + snapshots:
        out.append(f"    case 0x{w:08x}u: {codegen.normal_line(SWEEP_ADDR, w)} break;")
    out.extend(["    default: sweep_stopped = -1; return;", "    }", "    s->r[7] = 1;", "}"])
    # Run every digest cell, including refusals. Missing words must fail even if the
    # interpreter alone matches the digest. A routed cell checks dispatch, not two algorithms.
    out.extend(["static void prefix_form_run(CpuState *s, uint32_t w) {",
                "    sweep_stopped = 0;", "    switch (w) {"])
    for word in PREFIX_FORM_WORDS + PREFIX_ROUTED_WORDS:
        body = codegen.vfpu_effect(SWEEP_ADDR, word)[0]
        if ("sr_vfpu_interp" in body) != (word in PREFIX_ROUTED_WORDS):
            raise AssertionError(f"unexpected prefix route for 0x{word:08x}")
        route = "interpreter" if word in PREFIX_ROUTED_WORDS else (
            "conditional" if "sr_vfpu_prefixed" in body else "direct")
        out.append(f"    case 0x{word:08x}u: /* {route} */ {body} break;")
    out.extend(["    default: sweep_stopped = -1;", "    }", "}"])
    # One function per chunk keeps each switch small enough to compile quickly.
    out.append("#pragma GCC diagnostic push")
    out.append('#pragma GCC diagnostic ignored "-Wunused-variable"')
    chunks = (len(cases) + SWEEP_CHUNK - 1) // SWEEP_CHUNK
    for chunk in range(chunks):
        out.append(f"static void sweep_run_codegen_{chunk}(CpuState *s, int idx) {{")
        out.append("    switch (idx) {")
        for i in range(chunk * SWEEP_CHUNK, min(len(cases), (chunk + 1) * SWEEP_CHUNK)):
            out.append(f"    case {i}: {bodies[i]} break;")
        out.append("    default: break;")
        out.append("    }")
        out.append("}")
    mutants = [(i, mutant_body(str(body))) for i, body in enumerate(bodies)]
    mutants = [(i, body) for i, body in mutants if body is not None]
    if not mutants:
        raise AssertionError("the sweep mutant matched no vadd instance")
    out.append(f"#define SWEEP_NMUTANTS {len(mutants)}")
    out.append("static const int sweep_mutant_case[SWEEP_NMUTANTS] = {")
    out.append("    " + ", ".join(str(i) for i, _ in mutants))
    out.append("};")
    out.append("static void sweep_run_mutant(CpuState *s, int m) {")
    out.append("    sweep_stopped = 0;")
    out.append("    switch (m) {")
    for m, (_, body) in enumerate(mutants):
        out.append(f"    case {m}: {body} break;")
    out.append("    default: break;")
    out.append("    }")
    out.append("}")
    out.append("#pragma GCC diagnostic pop")
    out.append("#undef fprintf")
    out.append("#undef sr_unimplemented")
    out.append("static void sweep_run_codegen(CpuState *s, int idx) {")
    out.append("    sweep_stopped = 0;")
    out.append(f"    switch (idx / {SWEEP_CHUNK}) {{")
    for chunk in range(chunks):
        out.append(f"    case {chunk}: sweep_run_codegen_{chunk}(s, idx); break;")
    out.append("    default: break;")
    out.append("    }")
    out.append("}")
    out.append("")
    return out


def _memory_fixture() -> list[str]:
    """Run the same raw instructions through generated C and the VFPU interpreter."""
    pc = 0x08900000
    words = (
        0xC882000D,  # lv.s, +12(a0), physical lane 9
        0xC8A3FFFD,  # lv.s, -4(a1), physical lane 13
        0xE8A5FFF6,  # sv.s, -12(a1), physical lane 22
        0xD8850011,  # lv.q, +16(a0), transposed lanes 17,21,25,29
        0xF8850021,  # sv.q, +32(a0), same transposed lanes
        0xF48C0034,  # svl.q +52(a0), writes +52 and +48
        0xF48C0046,  # svr.q +68(a0), writes +68, +72 and +76
        0xD4880046,  # lvr.q +68(a0), loads the three words just written
    )
    out = [f"#define GENERATED_VFPU_MEMORY_PC 0x{pc:08x}u",
           "static const uint32_t generated_vfpu_memory_words[] = {"]
    out.extend(f"    0x{word:08x}u," for word in words)
    out.append("};")
    for name, lle in (("default", False), ("lle", True)):
        out.append(f"static void generated_vfpu_memory_{name}(CpuState *s) {{")
        for i, word in enumerate(words):
            out.append("    " + codegen.normal_line(pc + 4 * i, word, lle_cpu=lle))
        out.append("}")
    guard_pc = pc + 0x40
    out.extend([
        f"#define GENERATED_VFPU_GUARD_PC 0x{guard_pc:08x}u",
        "static void generated_vfpu_svq_guard(CpuState *s) {",
        "    " + codegen.normal_line(guard_pc, 0xF8A50000, lle_cpu=True),  # sv.q vt=5,0(a1)
        "    " + codegen.normal_line(guard_pc + 4, 0x24070001, lle_cpu=True),  # addiu a3,zero,1
        "}",
    ])
    return out


def write_header(out_path: str, cases: list[tuple[int, str, int]], exotic_index: int,
                 cmp_range: tuple[int, int]) -> None:
    out = ["/* Generated by tools/vfpu_overlap_diff_gen.py. Do not edit. */", ""]
    out.append("#ifndef NAKAGAWA_VFPU_OVERLAP_DIFF_H")
    out.append("#define NAKAGAWA_VFPU_OVERLAP_DIFF_H")
    out.append("")
    out.append(f"#define OVERLAP_DIFF_NCASES {len(cases)}")
    out.append(f"#define OVERLAP_DIFF_VHDP_EXOTIC_INDEX {exotic_index}")
    out.append(f"#define OVERLAP_DIFF_CMP_FIRST {cmp_range[0]}")
    out.append(f"#define OVERLAP_DIFF_CMP_COUNT {cmp_range[1]}")
    out.append("")
    out.append("static const struct { uint32_t w; const char *name; } overlap_diff_cases[OVERLAP_DIFF_NCASES] = {")
    for w, name, _ in cases:
        out.append(f'    {{0x{w:08x}u, "{name}"}},')
    out.append("};")
    out.append("")
    # Emitted bodies are compiled with -w in generated chunks; some (matrix scalar forms) declare
    # a helper they do not read, which a -Werror strict compile of this header would reject.
    out.append("#pragma GCC diagnostic push")
    out.append('#pragma GCC diagnostic ignored "-Wunused-variable"')
    out.append("static void overlap_diff_run_codegen(CpuState *s, int idx) {")
    out.append("    switch (idx) {")
    for i, (w, name, _) in enumerate(cases):
        body, _, _ = codegen.vfpu_effect(0x08900000, w)
        out.append(f'    case {i}: /* {name} */ {body} break;')
    out.append("    default: break;")
    out.append("    }")
    out.append("}")
    out.append("#pragma GCC diagnostic pop")
    out.append("")
    out.extend(_memory_fixture())
    out.extend(_sweep_lines(*build_sweep_cases()))
    out.append("#endif /* NAKAGAWA_VFPU_OVERLAP_DIFF_H */")
    Path(out_path).write_text("\n".join(out) + "\n", encoding="ascii", newline="\n")
    sys.stderr.write(f"vfpu_overlap_diff_gen: {len(cases)} cases -> {out_path}\n")


def main(argv: list[str] | None = None) -> int:
    if argv is None:
        argv = sys.argv
    if len(argv) < 2:
        sys.stderr.write("usage: vfpu_overlap_diff_gen.py <out.h>\n")
        return 2
    cases, exotic_index, cmp_range = build_cases()
    write_header(argv[1], cases, exotic_index, cmp_range)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
