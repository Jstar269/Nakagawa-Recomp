# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Check operands, memory effects and control flow in C emitted for synthetic words."""

import operator
from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import codegen
from test_codegen_transfer_target_timing import FakeElf


PC = 0x1000
JR_RA = 0x03E00008
U32 = 0xFFFFFFFF
INTEGER = r"-?(?:0x[0-9a-fA-F]+|[0-9]+)[uU]?"
OPERATORS = {
    "+": operator.add, "-": operator.sub, "&": operator.and_, "|": operator.or_,
    ">>": operator.rshift, "<<": operator.lshift,
    "<=": operator.le, "<": operator.lt, ">=": operator.ge, ">": operator.gt,
    "==": operator.eq, "!=": operator.ne,
}


def integer(token):
    return int(token.rstrip("uU"), 0)


def i_word(opcode, base, rt, immediate):
    return opcode << 26 | base << 21 | rt << 16 | (immediate & 0xFFFF)


class EmittedEffectsTests(unittest.TestCase):
    def match(self, pattern, text):
        match = re.search(pattern, text)
        self.assertIsNotNone(match, f"Missing {pattern!r} in {text!r}")
        return match

    def binary_value(self, expression, registers):
        """Evaluate one emitted binary operation with explicit fixture operands."""
        atom = rf"(?:s->r\[\d+\]|_a|{INTEGER})"
        left, op, right = self.match(
            rf"^\s*({atom})\s*(>>|<<|<=|>=|==|!=|[-+&|<>])\s*({atom})\s*$", expression
        ).groups()
        a = registers[left] if left in registers else integer(left)
        b = registers[right] if right in registers else integer(right)
        return OPERATORS[op](a, b)

    def body(self, words, *, lle_cpu=False):
        elf = FakeElf({PC + 4 * i: word for i, word in enumerate(words)})
        return "\n".join(codegen.emit_function(
            elf, PC, [(PC, PC + 4 * len(words))], {PC}, lle_cpu=lle_cpu
        ))

    def test_lwr_merges_memory_into_the_old_target_on_the_right(self):
        # Distinct base and target registers, with an unaligned effective address.
        stmt, trace_addr, width = codegen.effect(PC, i_word(0x26, 4, 7, -3))
        target, helper, old_value, address = self.match(
            r"s->r\[(\d+)\]\s*=\s*(sr_lw\w+)\(s->r\[(\d+)\],\s*([^;]+)\);", stmt
        ).groups()
        self.assertEqual((int(target), helper, int(old_value)), (7, "sr_lwr", 7))
        self.assertEqual(self.binary_value(address, {"s->r[4]": 0x2004}) & U32, 0x2001)
        self.assertEqual((trace_addr, width), (None, 0))

    def test_swl_traces_the_aligned_word_containing_the_store(self):
        stmt, trace_addr, width = codegen.effect(PC, i_word(0x2A, 4, 7, 3))
        address, source, site = self.match(
            rf"sr_swl_pc\(([^,]+),\s*s->r\[(\d+)\],\s*({INTEGER})\);", stmt
        ).groups()
        access = self.binary_value(address, {"s->r[4]": 0x2000})
        self.assertEqual((access, int(source), integer(site)), (0x2003, 7, PC))
        self.assertIsNotNone(trace_addr)
        traced, op, mask = self.match(
            rf"\(\(([^)]+)\)\s*([&|])\s*~({INTEGER})\)", trace_addr
        ).groups()
        trace_value = self.binary_value(traced, {"s->r[4]": 0x2000})
        self.assertEqual((OPERATORS[op](trace_value, ~integer(mask)) & U32, width), (0x2000, 4))

    def test_lwc1_loads_the_word_at_base_plus_offset_into_ft(self):
        stmt, _, _ = codegen.effect(PC, i_word(0x31, 4, 7, -12))
        target, address = self.match(r"s->fi\[(\d+)\]\s*=\s*MEM_R32\(([^;]+)\);", stmt).groups()
        self.assertEqual(int(target), 7)
        self.assertEqual(self.binary_value(address, {"s->r[4]": 0x2010}) & U32, 0x2004)

    def test_swc1_stores_ft_and_traces_the_same_word(self):
        stmt, trace_addr, width = codegen.effect(PC, i_word(0x39, 4, 7, 12))
        address, source, site = self.match(
            rf"MEM_W32_PC\(([^,]+),\s*s->fi\[(\d+)\],\s*({INTEGER})\);", stmt
        ).groups()
        registers = {"s->r[4]": 0x2000}
        self.assertEqual((self.binary_value(address, registers), int(source), integer(site)), (0x200C, 7, PC))
        self.assertIsNotNone(trace_addr)
        self.assertEqual((self.binary_value(trace_addr.strip("()"), registers), width), (0x200C, 4))

    def test_guarded_lw_checks_the_same_effective_address_it_reads(self):
        stmt, _, _ = codegen.effect(PC, i_word(0x23, 4, 7, -12), lle_cpu=True)
        temp, address, width, write = self.match(
            r"uint32_t\s+(\w+)\s*=\s*([^;]+);\s*"
            r"if\s*\(sr_cpu_guard_access\(s,\s*\1,\s*(\d+)u,\s*(\d+),", stmt
        ).groups()
        self.assertRegex(stmt, rf"return;\s*\}}\s*s->r\[7\]\s*=\s*MEM_R32\({re.escape(temp)}\);")
        self.assertEqual(int(width), 4)
        self.assertEqual(int(write), 0)
        self.assertEqual(self.binary_value(address, {"s->r[4]": 0x2010}) & U32, 0x2004)

    def test_andi_clears_the_upper_half_even_when_immediate_bit_15_is_set(self):
        stmt, _, _ = codegen.effect(PC, i_word(0x0C, 4, 7, 0x8001))
        expression = self.match(r"s->r\[7\]\s*=\s*\(([^;]+)\);", stmt)[1]
        self.assertEqual(self.binary_value(expression, {"s->r[4]": 0xABCDFFFF}), 0x8001)

    def test_ext_extracts_exactly_the_requested_field(self):
        # Bits 4..6 contain 101. Use a source with set bits on both sides.
        word = 0x1F << 26 | 4 << 21 | 7 << 16 | (3 - 1) << 11 | 4 << 6
        stmt, _, _ = codegen.effect(PC, word)
        shift, op, mask = self.match(
            rf"s->r\[7\]\s*=\s*\(\(([^)]+)\)\s*([&|])\s*({INTEGER})\);", stmt
        ).groups()
        shifted = self.binary_value(shift, {"s->r[4]": 0x1DF})
        self.assertEqual(OPERATORS[op](shifted, integer(mask)), 5)

    def test_div_s_passes_fs_as_dividend_and_ft_as_divisor(self):
        # div.s f9,f4,f7. Keep the FCSR-aware helper and its input order.
        word = 0x11 << 26 | 0x10 << 21 | 7 << 16 | 4 << 11 | 9 << 6 | 3
        stmt, _, _ = codegen.effect(PC, word)
        registers = {name: int(index) for name, index in re.findall(r"(\w+)\s*=\s*s->f\[(\d+)\]", stmt)}
        dest, numerator, denominator = self.match(
            r"s->f\[(\d+)\]\s*=\s*sr_fpu_div_s\((\w+),\s*(\w+),\s*s->fcr31\)", stmt
        ).groups()
        self.assertEqual((int(dest), registers.get(numerator), registers.get(denominator)), (9, 4, 7))

    def test_blez_takes_the_zero_case(self):
        # $a0 is a live register whose value can be zero. Target is PC+12.
        text = self.body([i_word(6, 4, 0, 2), 0, 0, JR_RA, 0])
        predicate = self.match(r"uint32_t\s+_c\s*=\s*\(\(int32_t\)([^;]+)\);", text)[1]
        for value, taken in ((-1, True), (0, True), (1, False)):
            with self.subTest(value=value):
                self.assertEqual(self.binary_value(predicate, {"s->r[4]": value}), taken)

    def test_blezl_refuses_a_word_with_reserved_rt_bits(self):
        with self.assertRaises(codegen.Unsupported):
            codegen.cond_expr(i_word(22, 4, 5, 2))
        text = self.body([i_word(22, 4, 0, 2), 0, 0, JR_RA, 0])
        self.assertRegex(text, r"if\s*\(_c\)\s*\{[^{}]*goto\s+L_0000100c;")

    def test_beql_takes_equal_operands_and_annuls_the_slot_otherwise(self):
        slot = i_word(9, 7, 7, 1)  # addiu a3,a3,1
        text = self.body([i_word(20, 4, 5, 2), slot, 0, JR_RA, 0])
        predicate = self.match(r"uint32_t\s+_c\s*=\s*\(([^;]+)\);", text)[1]
        self.assertTrue(self.binary_value(predicate, {"s->r[4]": 1, "s->r[5]": 1}))
        self.assertFalse(self.binary_value(predicate, {"s->r[4]": 1, "s->r[5]": 2}))
        self.assertRegex(text, r"if\s*\(_c\)\s*\{[^{}]*s->r\[7\]\s*=[^{}]*goto\s+L_0000100c;")
        self.assertEqual(len(re.findall(r"s->r\[7\]\s*=", text)), 1)

    def test_bc2_likely_bit_controls_whether_the_slot_is_annulled(self):
        slot = i_word(9, 7, 7, 1)  # addiu a3,a3,1
        for likely in (False, True):
            with self.subTest(likely=likely):
                # bc2t/bc2tl on condition lane 2.
                branch = i_word(0x12, 8, (2 << 2) | (likely << 1) | 1, 2)
                text = self.body([branch, slot, 0, JR_RA, 0])
                transfer = self.match(r"if\s*\(_c\)\s*\{([^{}]*)\}", text)
                slot_write = self.match(r"s->r\[7\]\s*=", text)
                self.assertRegex(transfer[1], r"goto\s+L_0000100c;")
                if likely:
                    self.assertLess(transfer.start(), slot_write.start())
                    self.assertLess(slot_write.start(), transfer.end())
                else:
                    self.assertLess(slot_write.start(), transfer.start())
                self.assertEqual(len(re.findall(r"s->r\[7\]\s*=", text)), 1)

    def test_lle_ordinary_delay_slot_completes_without_raising_an_exception(self):
        # The SPECIAL opcode alone cannot make ADDU a SYSCALL or BREAK.
        slot = 4 << 21 | 5 << 16 | 7 << 11 | 0x21  # addu a3,a0,a1
        text = self.body([JR_RA, slot], lle_cpu=True)
        self.assertRegex(text, r"s->r\[7\]\s*=\s*\(s->r\[4\]\s*\+\s*s->r\[5\]\)")
        self.assertNotIn("sr_cpu_raise_exception(", text)

    def test_jr_syscall_bridge_delivers_the_encoded_syscall_number(self):
        syscall = 0x54321
        text = self.body([(25 << 21) | 8, (syscall << 6) | 0x0C])  # jr t9; syscall
        number, site = self.match(rf"sr_raw_syscall\(s,\s*({INTEGER}),\s*({INTEGER})\);", text).groups()
        self.assertEqual((integer(number), integer(site)), (syscall, PC + 4))

    def test_sv_s_preserves_the_register_high_bits_and_negative_offset(self):
        # Encoded vt=69 selects matrix 1, column 1, row 2. Low bits carry vt,
        # so they must be removed before treating the displacement as signed.
        word = i_word(0x3A, 4, 5, -12) | 2
        stmt, trace_addr, width = codegen.effect(PC, word)
        address, source = self.match(r"MEM_W32_PC\(\(([^)]+)\),\s*s->vi\[(\d+)\],", stmt).groups()
        registers = {"s->r[4]": 0x2010}
        self.assertEqual((self.binary_value(address, registers), int(source)), (0x2004, 22))
        self.assertIsNotNone(trace_addr)
        self.assertEqual((self.binary_value(trace_addr.strip("()"), registers), width), (0x2004, 4))

    def test_lv_q_and_sv_q_use_all_four_encoded_transposed_lanes(self):
        # vt=37 selects a row across matrix 1, using physical indices 17,21,25,29.
        expected = [(0, 17), (4, 21), (8, 25), (12, 29)]
        for lle_cpu in (False, True):
            with self.subTest(lle_cpu=lle_cpu):
                load, _, _ = codegen.effect(PC, i_word(0x36, 4, 5, 16) | 1, lle_cpu=lle_cpu)
                store, _, _ = codegen.effect(PC, i_word(0x3E, 4, 5, 16) | 1, lle_cpu=lle_cpu)
                loads = re.findall(r"s->vi\[(\d+)\]\s*=\s*MEM_R32\(([^)]+)\)", load)
                stores = re.findall(r"MEM_W32_PC\(([^,]+),\s*s->vi\[(\d+)\]", store)
                self.assertEqual([(self.binary_value(addr, {"_a": 0}), int(reg)) for reg, addr in loads], expected)
                self.assertEqual([(self.binary_value(addr, {"_a": 0}), int(reg)) for addr, reg in stores], expected)

    def test_lle_sv_q_fast_stores_require_alignment_and_full_span(self):
        stmt, _, _ = codegen.effect(PC, i_word(0x3E, 4, 5, 16), lle_cpu=True)
        guard, fast_path, fallback = self.match(
            r"if\s*\(\(_a\s*&\s*15u\)\s*==\s*0\s*(&&|\|\|)\s*sr_guest_span_writable\(_a,\s*16u\)\)"
            r"\s*\{([^{}]*)\}\s*else\s*\{(.*)\}", stmt
        ).groups()
        permits_fast_path = {"&&": operator.and_, "||": operator.or_}[guard]
        for aligned, writable, allowed in ((True, True, True), (True, False, False), (False, True, False)):
            with self.subTest(aligned=aligned, writable=writable):
                self.assertEqual(permits_fast_path(aligned, writable), allowed)
        self.assertEqual(fast_path.count("MEM_W32_PC("), 4)
        self.assertEqual(stmt.count("MEM_W32_PC("), 4)
        self.assertIn("sr_vfpu_interp(", fallback)


if __name__ == "__main__":
    unittest.main()
