# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Check the emitted effects of synthetic Allegrex instructions without compiling C."""

import operator
from pathlib import Path
import re
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import codegen
from test_codegen_transfer_target_timing import FakeElf, JR_RA


PC = 0x1000
OPS = {
    "&": operator.and_, "|": operator.or_, "^": operator.xor,
    "<<": operator.lshift, ">>": operator.rshift,
    "<": operator.lt, "<=": operator.le, ">": operator.gt, "==": operator.eq, "!=": operator.ne,
    "+": operator.add, "-": operator.sub, "/": operator.floordiv, "%": operator.mod,
}


def special(fn, *, rs=0, rt=0, rd=0, sa=0):
    return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | fn


def cop1(fmt, fs, *, ft=0, fd=0, fn=0):
    return (0x11 << 26) | special(fn, rs=fmt, rt=ft, rd=fs, sa=fd)


def vfpu4(group, sub, *, vd=0, vs=0, size_bits=0):
    return (0x34 << 26) | (group << 21) | (sub << 16) | (vs << 8) | size_bits | vd


def emitted(word, **kwargs):
    return codegen.effect(PC, word, **kwargs)[0]


def body(words, *, known=(), **kwargs):
    elf = FakeElf({PC + 4 * i: word for i, word in enumerate(words)})
    with patch.object(codegen, "GUEST_SP_ENTRIES", set()):
        return "\n".join(codegen.emit_function(
            elf, PC, [(PC, PC + 4 * len(words))], {PC, *known}, **kwargs,
        ))


class EmittedInstructionTests(unittest.TestCase):
    def capture(self, pattern, text):
        match = re.search(pattern, text)
        self.assertIsNotNone(match, f"{pattern!r} missing from {text!r}")
        return match.groups()

    def test_logic_distinguishes_shared_from_disjoint_bits(self):
        for name, word, expected in (
            ("and", special(0x24, rs=8, rt=9, rd=10), 0x30),
            ("or", special(0x25, rs=8, rt=9, rd=10), 0xF3),
            ("nor", special(0x27, rs=8, rt=9, rd=10), 0xFFFFFF0C),
            ("xori", (0x0E << 26) | (8 << 21) | (10 << 16) | 0x33, 0xC3),
        ):
            with self.subTest(name=name):
                negate, op, rhs = self.capture(
                    r"s->r\[10\]\s*=\s*\((~?)\(?s->r\[8\]\s*([&|^])\s*"
                    r"(s->r\[9\]|0x[\da-f]+u)\)\)?;", emitted(word),
                )
                value = OPS[op](0xF0, 0x33 if rhs == "s->r[9]" else int(rhs[:-1], 16))
                self.assertEqual((~value if negate else value) & 0xFFFFFFFF, expected)

    def test_slt_and_sltu_clear_destination_for_equal_operands(self):
        for fn in (0x2A, 0x2B):
            with self.subTest(fn=fn):
                op, = self.capture(
                    r"s->r\[10\]\s*=\s*\((?:\(int32_t\))?s->r\[8\]\s*(<=?)\s*"
                    r"(?:\(int32_t\))?s->r\[9\]\s*\?\s*1u\s*:\s*0u", emitted(
                        special(fn, rs=8, rt=9, rd=10)
                    ),
                )
                self.assertEqual(OPS[op](37, 37), 0)

    def test_shift_direction_and_signed_fill(self):
        for fn, value, expected in ((0, 0x123, 0x918), (3, -0x100, 0xFFFFFFE0)):
            with self.subTest(fn=fn):
                cast, direction, amount = self.capture(
                    r"((?:\(int32_t\))?)s->r\[9\]\s*(<<|>>)\s*(\d+)",
                    emitted(special(fn, rt=9, rd=10, sa=3)),
                )
                operand = value if cast else value & 0xFFFFFFFF
                self.assertEqual(OPS[direction](operand, int(amount)) & 0xFFFFFFFF, expected)

    def test_srlv_folds_large_counts_into_the_word(self):
        direction, op, mask = self.capture(
            r"s->r\[9\]\s*(<<|>>)\s*\(s->r\[8\]\s*([&|])\s*(\d+)\)",
            emitted(special(6, rs=8, rt=9, rd=10)),
        )
        count = OPS[op](36, int(mask))
        self.assertLess(count, 32, "The emitted C must have a defined shift count")
        self.assertEqual(OPS[direction](0xF0, count), 15)

    def test_rotate_keeps_bits_that_cross_the_word_boundary(self):
        for word, variable in (
            (special(2, rs=1, rt=9, rd=10, sa=4), False),
            (special(6, rs=8, rt=9, rd=10, sa=1), True),
        ):
            with self.subTest(word=hex(word)):
                code = emitted(word)
                if variable:
                    # A variable count of 36 leaves 4 low bits to rotate.
                    right, left = self.capture(
                        r"s->r\[9\]\s*(<<|>>)\s*\(s->r\[8\]\s*&\s*31\).*?"
                        r"s->r\[9\]\s*(<<|>>)\s*\(\(32u\s*-\s*\(s->r\[8\]\s*&\s*31\)\)\s*&\s*31\)",
                        code,
                    )
                    first, second = 4, 28
                else:
                    right, first, left, second = self.capture(
                        r"s->r\[9\]\s*(<<|>>)\s*(\d+)\)\s*\|\s*\(s->r\[9\]\s*(<<|>>)\s*(\d+)",
                        code,
                    )
                value = OPS[right](0x31, int(first)) | OPS[left](0x31, int(second))
                self.assertEqual(value & 0xFFFFFFFF, 0x10000003)
        self.assertRegex(emitted(special(2, rs=1, rt=9, rd=10)),
                         r"s->r\[10\]\s*=\s*s->r\[9\]\s*;")

    def test_movn_only_overwrites_destination_for_nonzero_guard(self):
        op, = self.capture(
            r"if\s*\(s->r\[9\]\s*(==|!=)\s*0\)\s*s->r\[10\]\s*=\s*s->r\[8\]",
            emitted(special(0x0B, rs=8, rt=9, rd=10)),
        )
        self.assertFalse(OPS[op](0, 0))
        self.assertTrue(OPS[op](1, 0))

    def test_clo_guards_the_undefined_zero_input_to_clz(self):
        op, boundary, count = self.capture(
            r"s->r\[8\]\s*(==|!=)\s*(0x[\da-fA-F]+)u\s*\?\s*(\d+)u\s*:"
            r"\s*\(uint32_t\)__builtin_clz\(~s->r\[8\]\)",
            emitted(special(0x17, rs=8, rd=10)),
        )
        self.assertTrue(OPS[op](0xFFFFFFFF, int(boundary, 16)))
        self.assertEqual(int(count), 32)
        self.assertFalse(OPS[op](0xFFFFFFFE, int(boundary, 16)))

    def test_byte_swaps_move_each_byte_to_its_partner(self):
        # Read the shifts on the byte-masked terms. Accept a mask before or after
        # the shift, as used by the two WSBH terms.
        for sa, expected in ((2, 0x34127856), (3, 0x78563412)):
            with self.subTest(sa=sa):
                code = emitted((0x1F << 26) | special(0x20, rt=9, rd=10, sa=sa))
                rhs, = self.capture(r"s->r\[10\]\s*=\s*([^;]+)", code)
                terms = re.split(r"(?<=\))\s*([|&])\s*(?=\(\()", rhs)
                moved = []
                for term in terms[::2]:
                    if re.search(r"s->r\[9\]\s*&", term):
                        mask, op, count = self.capture(
                            r"&\s*(0x[\da-fA-F]+)u\)\s*(<<|>>)\s*(\d+)", term,
                        )
                        moved.append(OPS[op](0x12345678 & int(mask, 16), int(count)))
                    else:
                        op, count, mask = self.capture(
                            r"(<<|>>)\s*(\d+)\)\s*&\s*(0x[\da-fA-F]+)u", term,
                        )
                        moved.append(OPS[op](0x12345678, int(count)) & int(mask, 16))
                value = moved[0]
                for op, term in zip(terms[1::2], moved[1:], strict=True):
                    value = OPS[op](value, term)
                self.assertEqual(value & 0xFFFFFFFF, expected)

    def test_seb_and_seh_preserve_the_selected_sign_bit(self):
        for sa, width in ((0x10, 8), (0x18, 16)):
            with self.subTest(width=width):
                sign, bits = self.capture(
                    r"\((u?)int(8|16)_t\)s->r\[9\]",
                    emitted((0x1F << 26) | special(0x20, rt=9, rd=10, sa=sa)),
                )
                self.assertEqual(int(bits), width)
                self.assertEqual(sign, "", f"Bit {width - 1} must extend into the high bits")

    def test_mult_and_multu_extract_high_word_of_product(self):
        for fn, product, expected in ((0x18, -0x200000002, 0xFFFFFFFD),
                                      (0x19, 0x200000001, 2)):
            with self.subTest(fn=fn):
                op, count = self.capture(
                    r"s->hi\s*=\s*\(uint32_t\)\(_p\s*(<<|>>)\s*(\d+)\)",
                    emitted(special(fn, rs=8, rt=9)),
                )
                self.assertEqual(OPS[op](product, int(count)) & 0xFFFFFFFF, expected)

    def test_division_writes_distinct_quotient_and_remainder(self):
        for fn in (0x1A, 0x1B):
            with self.subTest(fn=fn):
                code = emitted(special(fn, rs=8, rt=9))
                nonzero, = self.capture(r"if\s*\(_b\s*!=\s*0\)\s*\{([^}]+)", code)
                operands = {"_a": 17, "_b": 5}
                for dest, expected in (("lo", 3), ("hi", 2)):
                    left, op, right = self.capture(
                        rf"s->{dest}\s*=\s*(?:\(uint32_t\)\()?(_[ab])\s*([/%])\s*(_[ab])",
                        nonzero,
                    )
                    self.assertEqual(OPS[op](operands[left], operands[right]), expected)

    def test_division_by_zero_uses_the_dividend_for_hilo(self):
        for fn, dividend, expected in ((0x1A, -7, 1), (0x1B, 0xFFFF, 0xFFFF)):
            with self.subTest(fn=fn):
                code = emitted(special(fn, rs=8, rt=9))
                op, limit, yes, no, remainder = self.capture(
                    r"else\s*\{s->lo\s*=\s*_a\s*(<=?|>)\s*(0x[\da-fA-F]+u|0)"
                    r"\s*\?\s*(0x[\da-fA-F]+|\d+)u\s*:\s*(0x[\da-fA-F]+|\d+)u;"
                    r"\s*s->hi\s*=\s*(?:\(uint32_t\))?(_[ab]);", code,
                )
                self.assertEqual(int(yes if OPS[op](dividend, int(limit.rstrip("u"), 0))
                                     else no, 0), expected)
                self.assertEqual(remainder, "_a", "HI must retain the dividend")

    def test_hilo_moves_keep_each_registers_data_flow(self):
        for fn, dest, source in (
            (0x10, "s->r[10]", "s->hi"), (0x11, "s->hi", "s->r[8]"),
            (0x12, "s->r[10]", "s->lo"), (0x13, "s->lo", "s->r[8]"),
        ):
            with self.subTest(fn=fn):
                rs, rd = (0, 10) if fn in (0x10, 0x12) else (8, 0)
                self.assertRegex(emitted(special(fn, rs=rs, rd=rd)),
                                 rf"{re.escape(dest)}\s*=\s*{re.escape(source)}\s*;")

    def test_cop0_moves_fall_through_on_success(self):
        for cop_rs, helper in ((0, "mfc0"), (4, "mtc0")):
            with self.subTest(helper=helper):
                code = emitted((0x10 << 26) | special(0, rs=cop_rs, rt=9, rd=12), lle_cpu=True)
                op, limit = self.capture(
                    rf"sr_cp0_{helper}\([^)]*\)\s*(<=?)\s*(\d+)\)\s*\{{[^}}]*return;", code,
                )
                self.assertFalse(OPS[op](0, int(limit)), "A successful move must continue")
                self.assertTrue(OPS[op](-1, int(limit)), "A failed move must stop the body")

    def test_fpu_control_reads_distinguish_revision_fcsr_and_reserved_registers(self):
        for fs, expected in ((0, 0x3351), (3, 0), (31, 0x800003)):
            with self.subTest(fs=fs):
                reg, op, fcsr_reg, revision_reg, revision, reserved = self.capture(
                    r"\((\d+)\s*(==|!=)\s*(\d+)\s*\?\s*s->fcr31\s*:\s*"
                    r"\(\d+\s*==\s*(\d+)\s*\?\s*(0x[\da-f]+)u\s*:\s*(\d+)u",
                    emitted(cop1(2, fs, ft=9)),
                )
                value = (0x800003 if OPS[op](int(reg), int(fcsr_reg))
                         else int(revision, 16) if fs == int(revision_reg) else int(reserved))
                self.assertEqual(value, expected)

    def test_fpu_control_write_preserves_fcc0_only_on_fcsr_writes(self):
        for fs in (3, 31):
            with self.subTest(fs=fs):
                reg, op, fcsr_reg, mask = self.capture(
                    r"if\s*\((\d+)\s*(==|!=)\s*(\d+)\)\s*"
                    r"\{\s*s->fcr31\s*=\s*s->r\[9\]\s*&\s*~(0x[\da-f]+)u",
                    emitted(cop1(6, fs, ft=9)),
                )
                fcsr = 3
                if OPS[op](int(reg), int(fcsr_reg)):
                    fcsr = 0xFE800000 & ~int(mask, 16)
                self.assertEqual(fcsr, 0x800000 if fs == 31 else 3)

    def test_mul_s_canonicalizes_only_exact_infinity_times_exact_zero(self):
        code = emitted(cop1(0x10, 3, ft=5, fd=7, fn=2))
        guard, nan_bits = self.capture(
            r"if\s*\((.*?)\)\s*s->fi\[7\]\s*=\s*(0x[\da-f]+)u;",
            code,
        )
        for left, right, canonical in (
            (0xFF800000, 0, True), (0x80000000, 0x7F800000, True),
            (0x3F800000, 0, False), (0x80000000, 0x40000000, False),
            (0x7F800000, 1, False), (1, 0xFF800000, False),
        ):
            with self.subTest(fs=hex(left), ft=hex(right)):
                words = {"_ab": left, "_bb": right}
                sides = re.split(r"\)\)\s*\|\|\s*\(\(", guard, maxsplit=1)
                self.assertEqual(len(sides), 2, guard)
                results = []
                for side in sides:
                    condition = re.findall(
                        r"\((_[ab]b)\s*&\s*(0x[\da-f]+)u\)\s*(==|!=)\s*(0x[\da-f]+|0)u",
                        side,
                    )
                    self.assertEqual(len(condition), 2, side)
                    first, second = (
                        OPS[op](words[reg] & int(mask, 16), int(value, 0))
                        for reg, mask, op, value in condition
                    )
                    results.append(first and second if "&&" in side else first or second)
                self.assertEqual(any(results), canonical)
        self.assertEqual(int(nan_bits, 16), 0x7FC00000)

    def test_add_and_sub_s_route_the_ordered_operands_to_the_scoped_helper(self):
        for fn, name in ((0, "add"), (1, "sub")):
            with self.subTest(operation=name):
                self.assertRegex(
                    emitted(cop1(0x10, 3, ft=5, fd=7, fn=fn)),
                    rf"_a\s*=\s*s->f\[3\]\s*,\s*_b\s*=\s*s->f\[5\];\s*"
                    rf"s->f\[7\]\s*=\s*sr_fpu_{name}_s\(_a,\s*_b,\s*s->fcr31\)",
                )

    def test_abs_and_neg_s_apply_the_correct_sign_operations(self):
        for fn, expression in ((5, r"fabsf\(s->f\[3\]\)"), (7, r"-\s*s->f\[3\]")):
            with self.subTest(fn=fn):
                self.assertRegex(emitted(cop1(0x10, 3, fd=7, fn=fn)),
                                 rf"s->f\[7\]\s*=\s*{expression}\s*;")

    def test_vfpu_single_load_uses_the_split_register_field_and_signed_offset(self):
        # lv.s register name 35 (physical lane 13), -4(r8).
        word = (0x32 << 26) | (8 << 21) | (3 << 16) | 0xFFFD
        for offset, encoding in ((-4, word), (12, (word & ~0xFFFF) | 13)):
            with self.subTest(offset=offset):
                lane, actual = self.capture(
                    r"s->vi\[(\d+)\]\s*=\s*MEM_R32\(\(s->r\[8\]\s*\+\s*(-?\d+)\)\)",
                    emitted(encoding),
                )
                self.assertEqual((int(lane), int(actual)), (13, offset))

    def test_partial_quad_only_marks_the_store_as_a_memory_write(self):
        for op, size in ((0x35, 0), (0x3D, 16)):
            with self.subTest(op=op):
                word = (op << 26) | (8 << 21) | (4 << 16) | 6
                code = codegen.normal_line(PC, word)
                self.assertRegex(code, rf"sr_vfpu_interp\(s,\s*0x{word:08x}u\)")
                address = r"\(s->r\[8\]\s*\+\s*0x0*4u\)" if size else "0u"
                self.assertRegex(code, rf"sr_end\(s,\s*{address},\s*{size}\);\s*$")

    def test_vcmovt_selects_the_encoded_condition_bit(self):
        code = emitted(vfpu4(0x15, 5, vd=4, vs=8, size_bits=0x80))
        bit, condition = self.capture(
            r"s->vfpuCtrl\[3\]\s*>>\s*(\d+)\)\s*&\s*1u\)\s*==\s*(\d+)u", code,
        )
        self.assertEqual((int(bit), int(condition)), (5, 1))
        self.assertRegex(code, r"sr_vwrite\(s,\s*\(const uint8_t\[\]\)\{16,\s*17\},\s*_d,\s*2,")

    def test_vzero_and_vone_fill_every_lane_with_the_named_constant(self):
        for sub, value in ((6, 0.0), (7, 1.0)):
            with self.subTest(sub=sub):
                code = emitted(vfpu4(0, sub, vd=4, size_bits=0x8080))
                lanes, literal = self.capture(
                    r"_i\s*<\s*(\d+);[^)]*\)\s*_d\[_i\]\s*=\s*([\d.]+)f", code,
                )
                self.assertEqual((int(lanes), float(literal)), (4, value))
                self.assertRegex(code, r"sr_vwrite\(s,\s*\(const uint8_t\[\]\)"
                                       r"\{16,\s*17,\s*18,\s*19\},\s*_d,\s*4,")

    def test_vidt_places_its_one_at_the_encoded_lane(self):
        values, = self.capture(
            r"float _d\[4\]\s*=\s*\{([^}]+)\}",
            emitted(vfpu4(0, 3, vd=2, size_bits=0x8080)),
        )
        self.assertEqual([float(x.strip().rstrip("f")) for x in values.split(",")],
                         [0.0, 0.0, 1.0, 0.0])

    def test_vrot_recomputes_cosine_from_the_aliased_sine_lane(self):
        # Transposed pair in matrix 1 covers scalar names 4 and 5. Name 5,
        # the angle source, is the sine lane.
        word = (0x3C << 26) | (7 << 23) | (29 << 21) | (4 << 16) | (5 << 8) | 0xA4
        code = emitted(word)
        self.assertRegex(code, r"_d\[1\]\s*=\s*_si;[^}]*"
                               r"_d\[0\]\s*=\s*sr_vfpu_cos\(_d\[1\]\)")

    def test_vcrs_gathers_the_right_operand_from_its_own_matrix(self):
        word = (0x19 << 26) | (5 << 23) | (8 << 16) | (4 << 8) | 0x8000
        lanes, = self.capture(
            r"sr_vread\(_t,\s*s,\s*\(const uint8_t\[\]\)\{([\d, ]+)\}\s*,\s*3\b",
            emitted(word),
        )
        self.assertEqual([int(i) for i in lanes.split(",")], [32, 33, 34])

    def test_vhdp_reads_a_triple_and_writes_its_scalar_destination(self):
        word = (0x19 << 26) | (4 << 23) | (8 << 16) | (4 << 8) | 0x8001
        code = emitted(word)
        self.assertRegex(code, r"sr_vread\(_t,\s*s,\s*\(const uint8_t\[\]\)\{32,\s*33,\s*34\},\s*3,")
        self.assertRegex(code, r"sr_vwrite\(s,\s*\(const uint8_t\[\]\)\{4\},\s*_dd,\s*1,")

    def test_vcrsp_reads_and_writes_the_encoded_triples(self):
        word = (0x3C << 26) | (5 << 23) | (8 << 16) | (4 << 8) | 0x8001
        code = emitted(word)
        self.assertRegex(code, r"sr_vread\(_t,\s*s,\s*\(const uint8_t\[\]\)\{32,\s*33,\s*34\},\s*3,")
        self.assertRegex(code, r"sr_vwrite\(s,\s*\(const uint8_t\[\]\)\{4,\s*5,\s*6\},\s*_d,\s*3,")

    def test_vs2i_unpacks_both_halves_of_each_word_in_order(self):
        code = emitted(vfpu4(1, 27, vd=4, vs=8, size_bits=0x80))
        low = re.findall(
            r"_d\[(\d+)\]\s*=\s*\(_s\[(\d+)\]\s*([&|])\s*(0x[\da-fA-F]+)u\)\s*<<\s*(\d+);",
            code,
        )
        high = re.findall(
            r"_d\[(-?\d+)\]\s*=\s*_s\[(\d+)\]\s*&\s*(0x[\da-fA-F]+)u;", code,
        )
        source = (0x1234ABCD, 0x7890EF56)
        actual = {int(dst): (OPS[op](source[int(src)], int(mask, 16)) << int(shift)) & 0xFFFFFFFF
                  for dst, src, op, mask, shift in low}
        actual.update({int(dst): source[int(src)] & int(mask, 16) for dst, src, mask in high})
        self.assertEqual(actual, {0: 0xABCD0000, 1: 0x12340000, 2: 0xEF560000, 3: 0x78900000})

    def test_vi2c_packs_only_each_sources_high_byte(self):
        code = emitted(vfpu4(1, 29, vd=3, vs=8, size_bits=0x8080))
        self.assertRegex(code, r"sr_vread\(\(float\*\)_s,\s*s,\s*\(const uint8_t\[\]\)"
                               r"\{32,\s*33,\s*34,\s*35\},\s*4,")
        packed = 0
        fields = re.findall(
            r"_v\s*=\s*_s\[(\d+)\];\s*_d\[0\]\s*\|=\s*"
            r"\(\(_v\s*>>\s*(\d+)\)\s*([&|])\s*(0x[\da-fA-F]+)u\)\s*<<\s*(\d+);", code,
        )
        self.assertEqual(len(fields), 4)
        words = (0x12345678, 0x789ABC31, 0xABCDEF42, 0xFABC8152)
        for src, right, op, mask, left in fields:
            packed |= OPS[op](words[int(src)] >> int(right), int(mask, 16)) << int(left)
        self.assertEqual(packed & 0xFFFFFFFF, 0xFAAB7812)

    def test_vi2s_quad_stops_after_two_packed_words(self):
        code = emitted(vfpu4(1, 31, vd=4, vs=8, size_bits=0x8080))
        op, = self.capture(r"for\s*\(int _i\s*=\s*0;\s*_i\s*(<=?)\s*_elems;", code)
        self.assertEqual([i for i in range(4) if OPS[op](i, 2)], [0, 1])

    def test_vi2us_packs_adjacent_halfwords(self):
        code = emitted(vfpu4(1, 30, vd=4, vs=8, size_bits=0x8080))
        op, step = self.capture(r"_high\s*=\s*_s\[_i\s*\*\s*2\s*([+-])\s*(\d+)\]", code)
        self.assertEqual([OPS[op](i * 2, int(step)) for i in range(2)], [1, 3])

    def test_vf2i_passes_the_selected_rounding_mode_and_scale(self):
        for mode in range(4):
            with self.subTest(mode=mode):
                actual = self.capture(
                    r"sr_vfpu_to_word\(_s\[_i\],\s*(\d+)u,\s*(\d+)u\)",
                    emitted(vfpu4(0x10 + mode, 7, vd=4, vs=8)),
                )
                self.assertEqual(tuple(map(int, actual)), (mode, 7))

    def test_vmscl_leaves_the_last_row_to_the_prefix_aware_write(self):
        word = (0x3C << 26) | (4 << 23) | (12 << 16) | (8 << 8) | 0x84
        code = emitted(word)
        direct = re.findall(r"s->v\[(\d+)\]\s*=\s*sr_vfpu_mul\(s->v\[(\d+)\],\s*_sc\)", code)
        self.assertCountEqual(direct, [("16", "32"), ("20", "36")])
        self.assertRegex(code, r"sr_vwrite\(s,\s*\(const uint8_t\[\]\)\{17,\s*21\},"
                               r"\s*_d,\s*2,\s*s->vfpuCtrl\[2\]\)")

    def test_vmmov_copies_to_the_named_matrix(self):
        word = (0x3C << 26) | (7 << 23) | (28 << 21) | (8 << 8) | 0x84
        code = emitted(word)
        copies = re.findall(r"s->v\[(\d+)\]\s*=\s*s->v\[(\d+)\];", code)
        self.assertCountEqual(copies, [("16", "32"), ("20", "36")])
        self.assertRegex(code, r"sr_vwrite\(s,\s*\(const uint8_t\[\]\)\{17,\s*21\},\s*_s,\s*2,")

    def test_bltz_takes_negative_values_and_leaves_zero_on_fallthrough(self):
        bltz = (1 << 26) | (8 << 21) | 3
        code = body([bltz, 0, JR_RA, 0, JR_RA, 0])
        op, = self.capture(r"_c\s*=\s*\(\(int32_t\)s->r\[8\]\s*([<>])\s*0\)", code)
        self.assertTrue(OPS[op](-1, 0))
        self.assertFalse(OPS[op](0, 0))

    def test_traps_in_a_branch_delay_slot_keep_their_distinct_causes(self):
        beq = (4 << 26) | (8 << 21) | (9 << 16) | 3
        for slot, cause in ((0x0C, 8), (0x0D, 9)):
            with self.subTest(slot=slot):
                args = self.capture(
                    r"sr_cpu_raise_exception\(s,\s*(\d+)u,\s*(0x[\da-f]+)u,\s*"
                    r"(0x[\da-f]+)u,\s*0u,\s*(\d+)u,\s*0u\)",
                    body([beq, slot, JR_RA, 0, JR_RA, 0], lle_cpu=True),
                )
                self.assertEqual(tuple(int(arg, 0) for arg in args), (cause, PC + 4, PC, 1))

    def test_no_link_jalr_keeps_the_caller_stack_restore(self):
        code = body([special(9, rs=25), 0])
        self.assertRegex(code, r"sr_tail_record\(s,\s*_t,\s*NULL,\s*_sp_entry,\s*1u\)")

    def test_external_branch_tails_distinguish_clean_and_loaded_stack_paths(self):
        # The first branch can leave with an untouched SP. Its fallthrough
        # loads a new SP before a second branch can exit to another address.
        beq = (4 << 26) | (8 << 21) | (9 << 16) | ((0x2000 - (PC + 4)) // 4)
        bne = (5 << 26) | (8 << 21) | (9 << 16) | ((0x3000 - (PC + 16)) // 4)
        code = body([beq, 0, 0x8C9D0000, bne, 0, JR_RA, 0])
        for target, restore, owes in ((0x2000, "_sp_entry", "1u"), (0x3000, "_sp_named", "_sp_kept")):
            with self.subTest(target=hex(target)):
                self.assertRegex(code, rf"s->pc\s*=\s*0x{target:08x}u;\s*"
                                       rf"sr_tail_record\(s,\s*s->pc,\s*NULL,\s*{restore},\s*{owes}\)")

    def test_direct_tail_after_sp_load_carries_the_runtime_stack_verdict(self):
        to_load = (4 << 26) | (8 << 21) | (9 << 16) | 3
        jump = (2 << 26) | (0x2000 >> 2)
        code = body([to_load, 0, JR_RA, 0, 0x8C9D0000, jump, 0], known=(0x2000,))
        self.assertRegex(code, r"sr_tail_record\(s,\s*0x00002000u,\s*f_00002000,"
                               r"\s*_sp_named,\s*_sp_kept\)")

    def test_unknown_tail_on_unmodified_stack_path_restores_the_entry_stack(self):
        # Only the other exit executes lw sp,0(a0). Its dynamic verdict
        # cannot change the clean path's obligation to restore entry SP.
        to_load = (4 << 26) | (8 << 21) | (9 << 16) | 3
        jump = (2 << 26) | (0x2000 >> 2)
        code = body([to_load, 0, jump, 0, 0x8C9D0000, JR_RA, 0])
        self.assertRegex(code, r"_t\s*=\s*0x00002000u;\s*"
                               r"sr_tail_record\(s,\s*_t,\s*NULL,\s*_sp_entry,\s*1u\)")

    def test_alternate_call_gate_checks_seen_update_and_previous_choice(self):
        # Feed the emitter the planned gate for a synthetic call site.
        jal = (3 << 26) | (0x2000 >> 2)
        site = {"rewrite": {"kind": "gate", "alternates": [0x3000]}}
        with (patch.object(codegen, "ENHANCEMENT_SITES", {PC: site}),
              patch.object(codegen, "ENHANCEMENT_APPLIED", set())):
            code = body([jal, 0, JR_RA, 0], known=(0x2000, 0x3000))
        # At update zero a first visit must not reuse zero-initialized state.
        # A new update uses an alternate only immediately after a stock call.
        self.assertRegex(code, r"if\s*\(_nk_alt_seen\s*&&\s*_nk_alt_last\s*==\s*_nk_u\)"
                               r"\s*_nk_st\s*=\s*_nk_alt_stock;")
        self.assertRegex(code, r"else\s*_nk_st\s*=\s*!\(_nk_alt_seen\s*&&\s*"
                               r"_nk_alt_last\s*\+\s*1u\s*==\s*_nk_u\s*&&\s*_nk_alt_stock\)")


if __name__ == "__main__":
    unittest.main()
