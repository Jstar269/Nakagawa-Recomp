# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Regression tests for analyze.py's tail-call promotion (found on 2026-07-18).

Background: 16 functions reached only by cross-function `j` tail jumps were
absorbed into whichever function linearly covered them, so the tail `j` had no
dispatch entry at runtime (silent NONPLT_MISS, same class as 0x000e1724).
Found by tools/ghidra_crosscheck.py against a ghidra-allegrex analysis.

The pure predicate is tested everywhere; the end-to-end discovery assertions
need explicit private-title opt-in and the real decrypted EBOOT.
"""

import os
import sys
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import analyze
import codegen
import entry_frame_balance

ELF = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                   "place_game_here", "EBOOT.elf")

# Ghidra-confirmed function entries, each preceded by a hard terminator and
# reached via `j` from a different function (see logs/ghidra_refs.log).
PROMOTED = [
    0x0003d1e4, 0x0003d27c, 0x00041cd4, 0x000629c4,
    0x0011d0ac, 0x0011d314, 0x00126864, 0x0018bd64,
    0x001b36ec, 0x001b39f4, 0x001b3b64, 0x001b4984,
    0x001e9cb8, 0x001ef2e0,
]

# Bottom-tested-loop artifacts: `j` targets inside their OWN function that sit
# after ordinary stores (fallthrough reaches them). Must NOT become entries.
NOT_PROMOTED = [0x0003d334, 0x0003d370]


class TestHardTerminator(unittest.TestCase):
    def test_returns_and_unconditional_jumps_are_hard_terminators(self):
        self.assertTrue(analyze._is_hard_terminator(0x03e00008))  # jr $ra
        self.assertTrue(analyze._is_hard_terminator(0x00400008))  # jr $v0
        self.assertTrue(analyze._is_hard_terminator(0x00400009))  # jalr $zero, $v0 (unlinked)
        self.assertTrue(analyze._is_hard_terminator(0x0804742b))  # j 0x11d0ac
        self.assertTrue(analyze._is_hard_terminator(0x10000005))  # b +0x18 (beq $0,$0)

    def test_non_terminators(self):
        self.assertFalse(analyze._is_hard_terminator(0x0c04742b))  # jal (returns)
        self.assertFalse(analyze._is_hard_terminator(0x0040f809))  # jalr (returns)
        self.assertFalse(analyze._is_hard_terminator(0x10400005))  # beqz $v0 (conditional)
        self.assertFalse(analyze._is_hard_terminator(0x10220005))  # beq $at,$v0 (conditional)
        self.assertFalse(analyze._is_hard_terminator(0xac650004))  # sw (plain store)
        self.assertFalse(analyze._is_hard_terminator(0x27bdffe8))  # addiu $sp (prologue)

    def test_static_branch_truth_is_shared_by_trace_and_frame_walk(self):
        for branch in (0x10000002, 0x10840002, 0x50840002, 0x18000002, 0x58000002):
            with self.subTest(branch=hex(branch)):
                # Skipped addiu would unbalance the frame if the walker invented a
                # fall-through edge. The taken path executes only its delay slot.
                elf = FakeElf({0x1000: branch, 0x1004: 0,
                               0x1008: 0x27BDFFF0, 0x100C: 0x03E00008, 0x1010: 0})
                ranges = [(0x1000, 0x1014)]
                self.assertEqual(analyze.branch_kind(branch), analyze.BRANCH_UNCOND)
                self.assertTrue(analyze.is_hard_terminator(branch))
                covered = set()
                analyze.trace_function(elf, 0x1000, ranges, covered, set(), set())
                self.assertEqual(covered, {0x1000, 0x1004, 0x100C, 0x1010})
                frame = entry_frame_balance.profile_entry(elf, 0x1000, ranges)
                self.assertEqual(frame.return_deltas, frozenset({0}))

    def test_conditional_and_reserved_branches_gain_no_static_truth(self):
        for branch in (0x10850002, 0x50850002, 0x18800002, 0x58800002,
                       0x18010002, 0x58010002):
            with self.subTest(branch=hex(branch)):
                self.assertEqual(analyze.branch_kind(branch), analyze.BRANCH_COND)
                self.assertFalse(analyze.is_hard_terminator(branch))
        self.assertEqual(analyze.branch_kind(0x04110002), analyze.BRANCH_LINK)


@unittest.skipUnless(
    os.environ.get("NK_PRIVATE_TITLE_TESTS") == "1" and os.path.isfile(ELF),
    "PRIVATE_INPUT: set NK_PRIVATE_TITLE_TESTS=1 and provide decrypted EBOOT.elf",
)
class TestTailcallPromotionOnEboot(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        elf = analyze.Elf(ELF)
        cls.starts, cls.ranges = analyze.analyze(elf)

    def test_ghidra_confirmed_tail_targets_are_entries(self):
        missing = ["0x%08x" % a for a in PROMOTED if a not in self.starts]
        self.assertEqual(missing, [],
                         "tail-call targets lost again (NONPLT_MISS risk): %s" % missing)

    def test_loop_test_blocks_are_not_promoted(self):
        wrongly = ["0x%08x" % a for a in NOT_PROMOTED if a in self.starts]
        self.assertEqual(wrongly, [],
                         "intra-function loop tests wrongly promoted: %s" % wrongly)


class FakeElf:
    def __init__(self, words, entry=0x1000):
        self.entry = entry
        self.words = words
        max_addr = max(words.keys())
        size = max_addr - 0x1000 + 4
        data = bytearray(size)
        for addr, w in words.items():
            off = addr - 0x1000
            data[off:off + 4] = w.to_bytes(4, "little")
        self.data = bytes(data)
        self.reloc = None
        self.shnum = 1
        self.shentsize = 40
        self.shstrndx = 0
        self.base = 0
        self.segments = [{"type": 1, "vaddr": 0x1000, "filesz": size, "memsz": size, "off": 0, "flags": 7}]
        self.sections = [{"nm": ".text", "typ": 1, "flags": 6, "addr": 0x1000, "off": 0, "size": size}]

    def read_at_vaddr(self, addr, size):
        res = bytearray()
        for a in range(addr, addr + size, 4):
            if a in self.words:
                res.extend(self.words[a].to_bytes(4, "little"))
            else:
                return None
        return bytes(res[:size])

    def sec(self, name):
        for s in self.sections:
            if s["nm"] == name:
                return s
        return None


class TestSyntheticTailcallPromotion(unittest.TestCase):
    def test_jalr_zero_tailcall_and_delay_slot_register_write_promotes_target(self):
        # Function 1 (0x1000): jumps to 0x1018, then ends with jalr $zero, $a0 and
        # a delay slot register write (addiu $a0, $a0, 4).
        # Target 0x1018 is preceded by 0x1010 (jalr $zero, $a0) and its delay slot.
        # It must be promoted as a function entry.
        j_1018 = (2 << 26) | ((0x1018 >> 2) & 0x03FFFFFF)
        words = {
            0x1000: 0x27BDFFF0,  # addiu $sp, $sp, -16
            0x1004: j_1018,      # j 0x1018
            0x1008: 0x00000000,  # nop
            0x100C: 0x00000000,  # nop
            0x1010: 0x00800009,  # jalr $zero, $a0 (unlinked tail call)
            0x1014: 0x24840004,  # addiu $a0, $a0, 4 (delay slot register write)
            0x1018: 0x03E00008,  # jr $ra
            0x101C: 0x00000000,  # nop
        }
        self.assertEqual((words[0x1010] >> 21) & 0x1F, 4)  # jalr reads $a0
        self.assertEqual((words[0x1014] >> 16) & 0x1F, 4)  # delay slot writes $a0
        elf = FakeElf(words)
        starts, _ = analyze.analyze(elf)
        self.assertIn(0x1018, starts, "jalr $zero tailcall target not promoted as function entry")

    def test_jr_tailcall_and_delay_slot_register_write_promotes_target(self):
        # Function 1 (0x1000): jumps to 0x1018, then ends with jr $a0 and
        # a delay slot register write (addiu $a0, $a0, 4).
        # Target 0x1018 is preceded by 0x1010 (jr $a0) and its delay slot.
        j_1018 = (2 << 26) | ((0x1018 >> 2) & 0x03FFFFFF)
        words = {
            0x1000: 0x27BDFFF0,  # addiu $sp, $sp, -16
            0x1004: j_1018,      # j 0x1018
            0x1008: 0x00000000,  # nop
            0x100C: 0x00000000,  # nop
            0x1010: 0x00800008,  # jr $a0 (unlinked tail call)
            0x1014: 0x24840004,  # addiu $a0, $a0, 4 (delay slot register write)
            0x1018: 0x03E00008,  # jr $ra
            0x101C: 0x00000000,  # nop
        }
        self.assertEqual((words[0x1010] >> 21) & 0x1F, 4)  # jr reads $a0
        self.assertEqual((words[0x1014] >> 16) & 0x1F, 4)  # delay slot writes $a0
        elf = FakeElf(words)
        starts, _ = analyze.analyze(elf)
        self.assertIn(0x1018, starts, "jr tailcall target not promoted as function entry")


def _jal(target):
    return (3 << 26) | ((target >> 2) & 0x03FFFFFF)


# Function f at 0x1000 ends with `jr $ra` at 0x1018; the leaf `jr $ra; v0 = 0` at
# 0x1020 sits right after that return's delay slot, so no fall-through reaches it.
def _trailing_leaf_words(la_hi, la_lo):
    return {
        0x1000: 0x27BDFFF0,  # addiu $sp, $sp, -16
        0x1004: 0xAFBF0000,  # sw $ra, 0($sp)
        0x1008: la_hi,
        0x100C: _jal(0x1040),  # register_callback(a1)
        0x1010: la_lo,         # delay slot
        0x1014: 0x8FBF0000,  # lw $ra, 0($sp)
        0x1018: 0x03E00008,  # jr $ra
        0x101C: 0x27BD0010,  # addiu $sp, $sp, 16
        0x1020: 0x03E00008,  # jr $ra            <- leaf callback
        0x1024: 0x00001025,  # or $v0, $zero, $zero
        0x1028: 0x00000000,
        0x102C: 0x00000000,
        0x1030: 0x00000000,
        0x1034: 0x00000000,
        0x1038: 0x00000000,
        0x103C: 0x00000000,
        0x1040: 0x03E00008,  # register_callback: jr $ra
        0x1044: 0x00000000,
    }


LUI_A1_0 = 0x3C050000          # lui $a1, 0
ADDIU_A1_LEAF = 0x24A51020     # addiu $a1, $a1, 0x1020
NOP = 0x00000000
BREAK = 0x0000000D


class TestAddressTakenEntries(unittest.TestCase):
    """A code pointer materialized by `lui` + `addiu` names a function entry.

    Retail callbacks and thread entries are often a leaf `jr $ra` placed right
    after the previous function's return. The analyzer folded every such stub
    into the previous function as a "trailing epilogue" and lost an `la` whose
    low half sat in a `jal` delay slot, so the pointer had no dispatch entry and
    the runtime stopped with UNRESOLVED_DISPATCH_TARGET.
    """

    def test_leaf_after_a_return_is_an_entry_when_its_address_is_taken(self):
        for name, words in (
            ("la low half in the jal delay slot", _trailing_leaf_words(LUI_A1_0, ADDIU_A1_LEAF)),
            ("la before the jal", {**_trailing_leaf_words(NOP, NOP),
                                   0x1004: LUI_A1_0, 0x1008: ADDIU_A1_LEAF}),
        ):
            with self.subTest(name):
                starts, _ = analyze.analyze(FakeElf(words))
                self.assertIn(0x1020, starts)

    def test_leaf_after_a_return_without_a_pointer_stays_folded(self):
        # The edge of the widened rule: nothing takes the stub's address, so it is
        # still covered by f and gets no entry of its own.
        starts, _ = analyze.analyze(FakeElf(_trailing_leaf_words(LUI_A1_0, NOP)))
        self.assertNotIn(0x1020, starts)

    def test_pointer_to_a_non_entry_word_stays_a_weak_signal(self):
        # An `la` naming a word that is neither `jr $ra` nor a prologue (here a
        # store in the middle of f) is not promoted, so f is not split there.
        words = _trailing_leaf_words(LUI_A1_0, 0x24A51004)  # addiu $a1, $a1, 0x1004
        starts, _ = analyze.analyze(FakeElf(words))
        self.assertNotIn(0x1004, starts)

    def _fini_elf(self, target_word):
        # Named .text is 0x1000..0x1040; the executable segment continues to
        # 0x1060, where a `.fini`-style routine at 0x1048 is registered by
        # pointer and never called directly.
        words = {
            0x1000: 0x27BDFFF0,  # addiu $sp, $sp, -16
            0x1004: 0xAFBF0000,  # sw $ra, 0($sp)
            0x1008: 0x3C040000,  # lui $a0, 0
            0x100C: _jal(0x1030),  # atexit(a0)
            0x1010: 0x24841048,  # addiu $a0, $a0, 0x1048 (delay slot)
            0x1014: 0x8FBF0000,  # lw $ra, 0($sp)
            0x1018: 0x03E00008,  # jr $ra
            0x101C: 0x27BD0010,  # addiu $sp, $sp, 16
            **{a: 0 for a in range(0x1020, 0x1030, 4)},
            0x1030: 0x03E00008,  # atexit: jr $ra
            0x1034: 0x00000000,
            0x1038: 0x00000000,
            0x103C: 0x00000000,
            0x1040: 0x00000000,
            0x1044: 0x00000000,
            0x1048: target_word,
            0x104C: 0xAFBF0000,  # sw $ra, 0($sp)
            0x1050: 0x8FBF0000,  # lw $ra, 0($sp)
            0x1054: 0x03E00008,  # jr $ra
            0x1058: 0x27BD0010,  # addiu $sp, $sp, 16
            0x105C: 0x00000000,
        }
        elf = FakeElf(words)
        elf.sections[0]["size"] = 0x40
        return elf

    def test_pointer_into_executable_bytes_outside_text_is_an_entry(self):
        starts, ranges = analyze.analyze(self._fini_elf(0x27BDFFF0))
        self.assertIn(0x1048, starts)
        self.assertTrue(analyze.in_ranges(0x1054, ranges))

    def test_branch_into_executable_bytes_outside_text_is_an_entry(self):
        # A taken branch reaches such code as a jump or a call does (#5961). A branch into the
        # bytes of a data section names no code.
        for name, branch in (("beq", 0x10800000), ("beql", 0x50800000), ("b", 0x10000000)):
            for section, found in ((None, True), (".rodata", False)):
                with self.subTest(name, section=section):
                    elf = self._fini_elf(0x24020001)  # addiu $v0, $zero, 1: no entry shape
                    words = {**elf.words, 0x1008: 0, 0x1010: 0,
                             0x1014: branch | ((0x1048 - 0x1018) >> 2),
                             0x1018: 0x8FBF0000, 0x101C: 0x03E00008, 0x1020: 0x27BD0010}
                    elf = FakeElf(words)
                    elf.sections[0]["size"] = 0x40
                    if section is not None:
                        elf.sections.append({"nm": section, "typ": 1, "flags": 2, "addr": 0x1040,
                                             "off": 0x40, "size": 0x20})
                    starts, ranges = analyze.analyze(elf)
                    self.assertEqual(0x1048 in starts, found)
                    self.assertEqual(analyze.in_ranges(0x1054, ranges), found)
                    self.assertFalse(analyze.in_ranges(0x1040, ranges))  # only what it reaches

    def test_pointer_outside_text_to_a_non_entry_word_is_ignored(self):
        starts, _ = analyze.analyze(self._fini_elf(0x8C820000))  # lw $v0, 0($a0)
        self.assertNotIn(0x1048, starts)


class TestCodeThatRunsOffTheNamedSections(unittest.TestCase):
    """A straight line that runs off the end of .text makes the next word an entry, as a jump
    there does, when code follows that no section names."""

    LEAF = (0x24420001, 0x03E00008, 0)  # addiu $v0, $v0, 1; jr $ra; nop

    def _analyzed(self, named, after, section=None, report=None, padding=()):
        words = {0x1000 + 4 * i: word for i, word in enumerate((*named, *padding, *after))}
        elf = FakeElf(words)
        elf.sections[0]["size"] = 4 * len(named)
        if section is not None:
            start = 4 * len((*named, *padding))
            elf.sections.append({"nm": section, "typ": 1, "flags": 2, "addr": 0x1000 + start,
                                 "off": start, "size": 4 * len(after)})
        return analyze.analyze(elf, report=report)

    def test_every_straight_line_makes_the_next_word_an_entry(self):
        load = 0x24020001  # addiu $v0, $zero, 1
        for name, named in (("word", (load,)), ("call", (_jal(0x1000), 0)),
                            ("call in the last word", (_jal(0x1000),)),
                            ("jalr", (0x0080F809, 0)), ("jalr in the last word", (0x0080F809,)),
                            ("bne", (0x1480FFFF, 0)),
                            ("bnel", (0x5480FFFF, 0)), ("bal", (0x0411FFFF, 0))):
            with self.subTest(name):
                # The slot of a transfer in the last word stands after the section.
                slot = (0,) if name.endswith("in the last word") else ()
                entry = 0x1000 + 4 * len((*named, *slot))
                starts, ranges = self._analyzed(named, (*slot, *self.LEAF, load, load))
                self.assertIn(entry, starts)
                self.assertNotIn(entry - 4, starts - {0x1000})  # a slot belongs to its transfer
                self.assertEqual(ranges, [(0x1000, entry + 12)])  # only what it reaches

    def test_a_line_that_a_transfer_ends_makes_none(self):
        for name, named in (("jr", (0x03E00008, 0)), ("jr, then a return", (0x03E00008, 0)),
                            ("j", (0x08000400, 0)), ("b", (0x1000FFFF, 0)), ("jalr $zero", (0x00800009, 0)),
                            ("eret", (0x42000018,))):
            with self.subTest(name):
                after = self.LEAF[1:] if name == "jr, then a return" else self.LEAF
                starts, ranges = self._analyzed(named, after)
                self.assertEqual(starts, {0x1000})
                self.assertEqual(ranges, [(0x1000, 0x1000 + 4 * len(named))])

    def test_bytes_that_are_no_code_make_none(self):
        load = 0x24020001
        for name, after, section in (("a data section", self.LEAF, ".rodata"), ("the end", (), None),
                                     ("padding before the end", (0, BREAK, 0xFFFFFFFF), None)):
            with self.subTest(name):
                self.assertEqual(self._analyzed((load,), after, section), ({0x1000}, [(0x1000, 0x1004)]))

    def test_padding_between_the_section_and_the_code_is_run_through(self):
        starts, ranges = self._analyzed((0x24020001,), (0, 0, *self.LEAF))
        self.assertEqual(starts, {0x1000, 0x1004})
        self.assertEqual(ranges, [(0x1000, 0x1018)])

    def test_padding_that_ends_the_section_is_no_line(self):
        # Nothing reaches the words after the return, so they do not make what follows code. A
        # call that reaches them does, and so does a gap that is more than padding.
        for name, fill in (("nop", 0), ("break", BREAK), ("break 7", 0x0007000D), ("erased", 0xFFFFFFFF)):
            with self.subTest(name):
                padded, report = (0x03E00008, 0, fill, fill), {}
                self.assertEqual(self._analyzed(padded, self.LEAF, report=report),
                                 ({0x1000, 0x1008}, [(0x1000, 0x1010)]))
                self.assertEqual(report["covered"], set(range(0x1000, 0x1010, 4)))
                starts, _ranges = self._analyzed((_jal(0x1010), 0, *padded), self.LEAF)
                self.assertEqual(starts, {0x1000, 0x1010, 0x1018})
        starts, _ranges = self._analyzed((0x03E00008, 0, 0, 0x24020001), self.LEAF)
        self.assertEqual(starts, {0x1000, 0x1008, 0x100C, 0x1010})

    def test_which_words_are_the_padding_that_ends_a_span(self):
        elf = FakeElf({0x1000 + 4 * i: word for i, word in enumerate(
            (0x24020001, 0, 0, 0x24020001, 0, BREAK, 0xFFFFFFFF))})
        for ranges, padding in (([(0x1000, 0x101C)], {0x1010, 0x1014, 0x1018}),
                                ([(0x1000, 0x100C), (0x1010, 0x1018)], {0x1004, 0x1008, 0x1010, 0x1014}),
                                ([(0x1004, 0x1008)], {0x1004}), ([(0x1000, 0x1010)], set())):
            with self.subTest(ranges=ranges):
                self.assertEqual({a for a in range(0xFFC, 0x1024, 4)
                                  if analyze.ends_in_padding(elf, a, ranges)}, padding)
        # Asked for each word of a long tail, it reads the tail once, not once per word.
        tail = FakeElf({0x1000 + 4 * i: 0 for i in range(500)})
        with mock.patch.object(tail, "read_at_vaddr", wraps=tail.read_at_vaddr) as read:
            self.assertTrue(all(analyze.ends_in_padding(tail, a, [(0x1000, 0x17D0)])
                                for a in range(0x1000, 0x17D0, 4)))
        self.assertLessEqual(read.call_count, 501)

    def test_the_ends_of_the_code_that_something_runs_off_are_reported(self):
        # A pointer can run the padding even when no direct transfer names it (#6200).
        load, ret, branch = 0x24020001, 0x03E00008, 0x14800004            # bne $a0, $zero, 0x1014
        for name, named, padding, entries, ends in (
                ("nothing", (ret, 0, 0, 0), (), (), set()),
                ("nothing after withdrawal", (ret, 0, 5, ret, 0, 0, 0), (), (), set()),
                # lui t8, 0; ori t8, t8, 0x1010; jr t8; nop
                ("address in code", (0x3C180000, 0x37181010, 0x03000008, 0, 0, 0), (), (), {0x1018}),
                ("pointer", (ret, 0, 0, 0), (), (0x1008,), {0x1010}),
                ("two pointers", (ret, 0, 0, 0), (), (0x1008, 0x100C), {0x1010}),
                ("pointer behind the section", (ret, 0), (0, 0), (0x1008,), {0x1010}),
                ("line", (load, load, 0, 0), (), (0x1008,), {0x1010}),
                ("line into its second word", (load, load, 0, 0), (), (0x100C,), {0x1010}),
                ("line, behind the section", (load, load), (0, 0), (0x1008,), {0x1008, 0x1010}),
                ("line, no padding", (load, load), (), (), {0x1008}),
                ("call that returns", (_jal(0x1000), 0, 0), (), (0x1008,), {0x100C}),
                ("call to it", (_jal(0x1010), 0, ret, 0, 0, 0), (), (), {0x1018}),
                ("call to it, behind the section", (_jal(0x1010), 0, ret, 0), (0, 0), (0x1010,), {0x1018}),
                ("jump to it", (0x08000404, 0, ret, 0, 0, 0), (), (), {0x1018}),
                ("the image starts in it", (0, 0), (), (), {0x1008}),
                ("branch between two entries", (branch, 0, ret, 0, 0, 0, 0), (), (0x1010, 0x1018),
                 {0x101C})):
            with self.subTest(name):
                report = {}
                starts, _ranges = self._analyzed(named, entries, ".rodata" if entries else None,
                                                 report, padding)
                self.assertLessEqual({0x1000, *entries}, starts)
                self.assertEqual(report["run_off"], ends)
        # With code behind the section: the build of a guest module owns .text alone, so its end counts too.
        report = {}
        self._analyzed((_jal(0x1010), 0, ret, 0, 0, 0), self.LEAF, report=report)
        self.assertEqual(report["run_off"], {0x1018})

    def test_only_an_address_with_a_body_can_make_padding_run_off(self):
        # docs/ARCHITECTURE.md, #6200. The return leaves a body of two nops at 0x1010.
        # Loading the second word's address must not give the first word a TAIL.
        for address, ends in ((0x1014, set()), (0x1010, {0x1018})):
            with self.subTest(address=address):
                words = (0x3C180000, 0x37180000 | address, 0x03E00008, 0, 0, 0)  # la t8, address; jr ra; nop
                elf = FakeElf({0x1000 + 4 * i: word for i, word in enumerate(words)})
                report = {}
                starts, ranges = analyze.analyze(elf, report=report)
                self.assertEqual(starts, {0x1000, 0x1010})
                space = codegen.AddressSpace(run_off=report["run_off"])
                with mock.patch.object(codegen, "ADDRESS_SPACE", space):
                    body = "\n".join(codegen.emit_function(elf, 0x1010, ranges, starts))
                self.assertEqual(report["run_off"], ends, body)
                self.assertEqual("sr_tail_record(" in body, bool(ends), body)

    def test_pointer_outside_the_captured_entries_adds_no_end(self):
        words = (0x03E00008, 0, 0, 0, 0x100C)
        elf = FakeElf({0x1000 + 4 * i: word for i, word in enumerate(words)})
        elf.sections[0]["size"] = 16
        elf.sections.append({"nm": ".rodata", "typ": 1, "flags": 2, "addr": 0x1010, "off": 16, "size": 4})
        report = {}
        starts, _ = analyze.analyze(elf, entries=(0x1000, 0x1008), report=report)
        self.assertEqual(starts, {0x1000, 0x1008})
        self.assertEqual(report["run_off"], set())

    def test_pointers_mark_each_section_separately(self):
        ret = 0x03E00008
        for pointers, ends in (((0, 0), set()), ((0x1008, 0), {0x1010}), ((0, 0x1024), {0x1028}),
                               ((0x1008, 0x1024), {0x1010, 0x1028})):
            with self.subTest(pointers):
                words = (ret, 0, 0, 0, *pointers, ret, 0, 0, 0)
                elf = FakeElf({0x1000 + 4 * i: w for i, w in enumerate(words)})
                elf.sections[0]["size"] = 16
                elf.sections.append({"nm": ".rodata", "typ": 1, "flags": 2, "addr": 0x1010,
                                     "off": 16, "size": 8})
                elf.sections.append({"nm": ".sceStub.text", "typ": 1, "flags": 6, "addr": 0x1018,
                                     "off": 24, "size": 16})
                discovery = analyze._Discovery(elf, None, False, True)
                analyze._seed_import_stubs(discovery)
                self.assertEqual(discovery.hc, {0x1018, 0x1020})
                report = {}
                analyze.analyze(elf, report=report)
                self.assertLessEqual(discovery.hc, report["hc"])
                self.assertEqual(report["run_off"], ends)

    def test_a_discovery_that_is_undone_forgets_the_ends_it_ran_off(self):
        d = analyze._Discovery(FakeElf({0x1000: 0x24020001, 0x1004: 0}), None, False, True)
        before = analyze._discovery_state(d)
        d.trace(0x1000, d.ranges)
        self.assertEqual(d.run_off, {0x1008})
        analyze._restore_discovery(d, before)
        self.assertEqual(d.run_off, set())


class TestPaddingAfterAReturn(unittest.TestCase):
    """Code that nothing names but that follows a return and its alignment padding starts at the
    first instruction after the padding (#5708). The word after the return stays an entry."""

    def _starts(self, after_return, *, returns=0x03E00008, more=()):
        words = [0x24420001, returns, 0, *after_return, 0x24420004, 0x03E00008, 0, *more]
        starts, _ = analyze.analyze(FakeElf({0x1000 + 4 * i: w for i, w in enumerate(words)}))
        return starts

    def test_the_first_instruction_after_the_padding_is_an_entry(self):
        for count in (1, 2, 5):
            with self.subTest(padding_words=count):
                self.assertEqual(self._starts([NOP] * count),
                                 {0x1000, 0x100C, 0x100C + 4 * count})

    def test_code_right_after_the_return_gets_one_entry(self):
        self.assertEqual(self._starts([]), {0x1000, 0x100C})

    def test_the_word_after_an_unconditional_branch_gains_no_second_entry(self):
        # `b 0x1000`: the padding before a loop head inside a function looks the same.
        self.assertEqual(self._starts([NOP], returns=0x1000FFFE), {0x1000, 0x100C})

    def test_code_a_function_already_owns_is_not_split(self):
        # The entry branches to 0x1014, the first instruction after the padding.
        words = {0x1000: 0x10400004, 0x1004: 0, 0x1008: 0x03E00008, 0x100C: 0, 0x1010: 0,
                 0x1014: 0x24420004, 0x1018: 0x03E00008, 0x101C: 0}
        self.assertEqual(analyze.analyze(FakeElf(words))[0], {0x1000, 0x1010})

    def test_a_bare_return_after_the_padding_stays_folded(self):
        # 0x24420004 is the slot of a `jr $ra` that starts right after the padding.
        words = [0x24420001, 0x03E00008, 0, NOP, 0x03E00008, 0x24420004]
        starts, _ = analyze.analyze(FakeElf({0x1000 + 4 * i: w for i, w in enumerate(words)}))
        self.assertEqual(starts, {0x1000, 0x100C})

    def test_padding_that_ends_the_image_names_no_entry(self):
        self.assertEqual(self._starts([], more=(NOP, NOP)), {0x1000, 0x100C, 0x1018})


def _computed_goto_words(index_def=0x30C3000C, inserted=(), la_low=0x24211030):
    # memset tail: v1 = n & 12; jr (pad_base - v1) into a ladder of word stores.
    # `inserted` words go between the index definition and the `la`.
    head = [index_def, *inserted,
            0x3C010000,  # lui $at, 0
            la_low,      # addiu $at, $at, 0x1030
            0x00230823,  # subu $at, $at, $v1
            0x00200008,  # jr $at
            0x30C60003]  # andi $a2, $a2, 3
    words = {0x1000 + 4 * i: 0 for i in range(9)}
    words.update({0x1000 + 4 * i: word for i, word in enumerate(head)})
    words.update({
        0x1024: 0xAC850008,  # sw $a1, 8($a0)
        0x1028: 0xAC850004,  # sw $a1, 4($a0)
        0x102C: 0xAC850000,  # sw $a1, 0($a0)
        0x1030: 0x00832021,  # addu $a0, $a0, $v1
        0x1034: 0x03E00008,  # jr $ra
        0x1038: 0x00000000,
    })
    return words


class TestGprWrites(unittest.TestCase):
    """The register-write decoder the bounded-goto match walks backwards with."""

    def test_each_instruction_class_reports_its_gpr_writes(self):
        cases = {
            0x0C000400: None,                  # jal
            0x10400002: None,                  # beqz $v0
            0x00200008: None,                  # jr $at
            0x0040F809: None,                  # jalr $v0
            0x45000002: None,                  # bc1f
            0x04110002: None,                  # bal (bgezal $zero)
            0x04130002: None,                  # bgezall $zero
            0x04AA7253: frozenset(),           # tlti $a1, 0x7253: a trap writes no GPR
            0x048C0007: frozenset(),           # teqi $a0, 7
            0x04850000: "unknown",             # REGIMM rt 5: no such instruction
            0x04AD0000: "unknown",             # REGIMM rt 0xD: no such instruction
            0x04AF0000: "unknown",             # REGIMM rt 0xF: no such instruction
            0x18A00002: None,                  # blez $a1
            0x18A10002: "unknown",             # blez with rt != 0: not a branch
            0x58A10002: "unknown",             # blezl with rt != 0
            0x5CA10002: "unknown",             # bgtzl with rt != 0
            0x0000000C: frozenset(),           # syscall
            0x00850018: frozenset(),           # mult $a0, $a1
            0x00000011: frozenset(),           # mthi $zero
            0x00852021: frozenset({4}),        # addu $a0, $a0, $a1
            0x00001810: frozenset({3}),        # mfhi $v1
            0x30C3000C: frozenset({3}),        # andi $v1, $a2, 12
            0x8C820000: frozenset({2}),        # lw $v0, 0($a0)
            0xC0820000: frozenset({2}),        # ll $v0, 0($a0)
            0xAC850000: frozenset(),           # sw $a1, 0($a0)
            0xC4800000: frozenset(),           # lwc1 $f0, 0($a0)
            0x44026000: frozenset({2}),        # mfc1 $v0, $f12
            0x4442F800: frozenset({2}),        # cfc1 $v0, $31
            0x44826000: frozenset(),           # mtc1 $v0, $f12
            0x46000000: frozenset(),           # add.s
            0x00801016: frozenset({2}),        # clz $v0, $a0 (SPECIAL on Allegrex)
            0x70020024: "unknown",             # Allegrex mfic/mtic opcode space
            0x7C8218C0: frozenset({2}),        # ext $v0, $a0, 3, 4
            0x7C021420: frozenset({2}),        # seb $v0, $v0
            0x7C02143B: "unknown",             # an unclassified SPECIAL3 form
            0x48000000: "unknown",             # VFPU/COP2 transfer
        }
        for word, expected in cases.items():
            with self.subTest(f"0x{word:08x}"):
                self.assertEqual(analyze._gpr_writes(word), expected)

    def test_unknown_or_unmapped_words_end_the_backward_walk(self):
        words = {0x1000: 0x30C3000C, 0x1004: 0x48000000, 0x1008: 0x00000000}
        self.assertIsNone(analyze._defining_word(FakeElf(words), 0x1000, 0x1008, 3))
        sparse = FakeElf({0x1000: 0x30C3000C, 0x1008: 0x00000000})
        self.assertIsNone(analyze._defining_word(sparse, 0x1000, 0x1008, 3))

    def test_a_trap_still_ends_the_backward_walk(self):
        # teqi writes no GPR, but reading through it would change the analysis of inputs that
        # analyzed before this change, so it still ends the walk (a nop does not).
        words = {0x1000: 0x30C3000C, 0x1004: 0x048C0007, 0x1008: 0x00000000}
        self.assertIsNone(analyze._defining_word(FakeElf(words), 0x1000, 0x1008, 3))
        words[0x1004] = 0x00000000
        self.assertEqual(analyze._defining_word(FakeElf(words), 0x1000, 0x1008, 3),
                         (0x1000, 0x30C3000C))


class TestBoundedComputedGoto(unittest.TestCase):
    PADS = {0x1024, 0x1028, 0x102C, 0x1030}
    RANGES = [(0x1000, 0x103C)]

    def test_every_pad_of_a_masked_goto_is_an_entry(self):
        starts, _ = analyze.analyze(FakeElf(_computed_goto_words()))
        self.assertEqual(self.PADS - set(starts), set())

    def test_shifted_index_names_the_scaled_pads(self):
        # andi $v1, $a2, 3; sll $v1, $v1, 2 -> the same four pads.
        words = _computed_goto_words(0x30C30003, inserted=(0x00031880,))  # sll $v1, $v1, 2
        targets = analyze.bounded_computed_goto_targets(FakeElf(words), self.RANGES)
        self.assertEqual(set(targets), self.PADS)

    def test_low_mask_bits_are_applied_before_word_alignment(self):
        for mask in (1, 2, 3):
            for combine, expected in ((0x00230823, {0x102C, 0x1030}),
                                      (0x00230821, {0x1030})):
                with self.subTest(mask=mask, combine=hex(combine)):
                    words = _computed_goto_words(0x30C30000 | mask)
                    words[0x100C] = combine
                    elf = FakeElf(words)
                    targets = analyze.bounded_computed_goto_targets(elf, self.RANGES)
                    self.assertEqual(set(targets), expected)
                    starts, _ = analyze.analyze(elf)
                    self.assertTrue(expected.issubset(starts))

    def test_zero_register_cannot_define_a_mask_or_materialized_base(self):
        # andi $zero, $a2, 4; subu $at, $at, $zero can reach only the base.
        words = _computed_goto_words(0x30C00004)
        words[0x100C] = 0x00200823
        self.assertEqual(analyze.bounded_computed_goto_targets(FakeElf(words), self.RANGES),
                         frozenset({0x1030}))
        # Nor may a discarded lui $zero fabricate the high half of a base.
        words = _computed_goto_words(la_low=0x24011030)
        words[0x1004] = 0x3C000000
        self.assertEqual(analyze.bounded_computed_goto_targets(FakeElf(words), self.RANGES),
                         frozenset())

    def test_masking_zero_cannot_invent_computed_goto_targets(self):
        for inserted in ((), (0x00031880,)):  # optional sll $v1, $v1, 2
            with self.subTest(inserted=inserted):
                words = _computed_goto_words(0x30030004, inserted=inserted)  # andi $v1, $zero, 4
                elf = FakeElf(words)
                self.assertEqual(analyze.bounded_computed_goto_targets(elf, self.RANGES),
                                 frozenset({0x1030}))
                starts, _ = analyze.analyze(elf)
                self.assertNotIn(0x102C if not inserted else 0x1020, starts)
        # A nonzero source remains variable, and a constant OR is not a mask.
        control = FakeElf(_computed_goto_words(0x30C30004))  # andi $v1, $a2, 4
        self.assertEqual(analyze.bounded_computed_goto_targets(control, self.RANGES),
                         frozenset({0x102C, 0x1030}))
        control = FakeElf(_computed_goto_words(0x34030004))  # ori $v1, $zero, 4
        self.assertEqual(analyze.bounded_computed_goto_targets(control, self.RANGES), frozenset())

    def test_unaligned_bases_name_the_aligned_executed_pads(self):
        for low in (0x24211031, 0x34211032, 0x24211033):
            with self.subTest(low=hex(low)):
                targets = analyze.bounded_computed_goto_targets(
                    FakeElf(_computed_goto_words(la_low=low)), self.RANGES)
                self.assertEqual(set(targets), self.PADS)

    def test_target_limit_counts_distinct_aligned_pads(self):
        # 256 raw offsets collapse to 64 word addresses on addition. Subtraction
        # from an aligned base reaches one extra word through the low-bit borrow.
        words = _computed_goto_words(0x30C300FF)
        words[0x100C] = 0x00230821
        ranges = [(0x1000, 0x1130)]
        targets = analyze.bounded_computed_goto_targets(FakeElf(words), ranges)
        self.assertEqual(targets, frozenset(range(0x1030, 0x1130, 4)))
        words[0x100C] = 0x00230823
        self.assertEqual(analyze.bounded_computed_goto_targets(FakeElf(words), [(0xF00, 0x1130)]),
                         frozenset())

    def test_a_trap_in_the_window_keeps_the_ladder_unresolved(self):
        # teqi $a0, 7 between the index definition and the jump: the ladder stays unresolved and
        # the analysis gains no entries, as before the REGIMM decoder classified traps.
        words = _computed_goto_words(inserted=(0x048C0007,))
        elf = FakeElf(words)
        self.assertEqual(set(analyze.bounded_computed_goto_targets(elf, self.RANGES)), set())
        starts, _ = analyze.analyze(elf)
        self.assertEqual(self.PADS & set(starts), set())
        # With a nop in the same place the ladder resolves.
        words = _computed_goto_words(inserted=(0x00000000,))
        targets = analyze.bounded_computed_goto_targets(FakeElf(words), self.RANGES)
        self.assertEqual(set(targets), self.PADS)

    def test_aligned_ori_and_addu_ladders_keep_their_pads(self):
        # An `ori` base and a base the index is added to (addu at, at, v1)
        # name the same four aligned pads.
        cases = {
            "ori base": _computed_goto_words(la_low=0x34211030),  # ori $at, $at, 0x1030
            "addu base": {**_computed_goto_words(la_low=0x24211024),  # addiu $at, $at, 0x1024
                          0x100C: 0x00230821},  # addu $at, $at, $v1
        }
        for name, words in cases.items():
            with self.subTest(name):
                targets = analyze.bounded_computed_goto_targets(FakeElf(words), self.RANGES)
                self.assertEqual(set(targets), self.PADS)

    def test_unbounded_or_clobbered_gotos_are_left_unresolved(self):
        cases = {
            # 256 pads: wider than COMPUTED_GOTO_MAX_TARGETS.
            "wide mask": _computed_goto_words(0x30C303FC),
            # The index is rewritten between the mask and the jump.
            "clobbered index": _computed_goto_words(inserted=(0x24630004,)),  # addiu $v1, $v1, 4
            # A pad would fall before the owned range.
            "pad outside the range": _computed_goto_words(la_low=0x24211004),
            # A branch splits the definition from the jump.
            "control transfer in between": _computed_goto_words(
                inserted=(0x10400002, 0x00000000)),  # beqz $v0, +2; nop
            # The index is not a masked value at all.
            "unmasked index": _computed_goto_words(0x00C01821),  # addu $v1, $a2, $zero
        }
        for name, words in cases.items():
            with self.subTest(name):
                self.assertEqual(
                    analyze.bounded_computed_goto_targets(FakeElf(words), self.RANGES),
                    frozenset())


if __name__ == "__main__":
    unittest.main()
