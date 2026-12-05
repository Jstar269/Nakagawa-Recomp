# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Structural entry-role classification regressions (issue #51).

Every fixture here is an owned synthetic MIPS word image or a small synthetic
ELF container -- no title bytes -- so the cases run host-neutral and in CI. They cover the
entry shapes a single ``known`` set conflates: interior epilogues, adjacent
functions, address-taken leaves, shared tails reached from several owners,
jump-table landing pads, and ordinary ``jalr`` targets.
"""

from __future__ import annotations

import contextlib
import io
import struct
import sys
from types import SimpleNamespace
import unittest
import unittest.mock
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import analyze  # noqa: E402
import entry_frame_balance as efb  # noqa: E402


# ---- tiny MIPS assembler, only the forms these fixtures need ----------------

def addiu(rt, rs, imm):
    return (0x09 << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def lw(rt, base, off):
    return (0x23 << 26) | (base << 21) | (rt << 16) | (off & 0xFFFF)


def sw(rt, base, off):
    return (0x2B << 26) | (base << 21) | (rt << 16) | (off & 0xFFFF)


def jr(rs=31):
    return (rs << 21) | 0x08


def jalr(rs, rd=31):
    return (rs << 21) | (rd << 11) | 0x09


def bvt(offset):
    """COP2 branch-on-true with condition code zero."""
    return (0x12 << 26) | (8 << 21) | (1 << 16) | (offset & 0xFFFF)


def j(target):
    return (0x02 << 26) | ((target >> 2) & 0x03FFFFFF)


def jal(target):
    return (0x03 << 26) | ((target >> 2) & 0x03FFFFFF)


def b(delta_insns):
    """Unconditional ``b`` (``beq $zero, $zero, off``)."""
    return (0x04 << 26) | (delta_insns & 0xFFFF)


def bne(rs, rt, delta_insns):
    return (0x05 << 26) | (rs << 21) | (rt << 16) | (delta_insns & 0xFFFF)


def bnel(rs, rt, delta_insns):
    return (0x15 << 26) | (rs << 21) | (rt << 16) | (delta_insns & 0xFFFF)


def bgezal(rs, delta_insns):
    """The linking REGIMM branch (``bal`` is ``bgezal $zero``)."""
    return (1 << 26) | (rs << 21) | (0x11 << 16) | (delta_insns & 0xFFFF)


def bgez(rs, delta_insns):
    return (1 << 26) | (rs << 21) | (0x01 << 16) | (delta_insns & 0xFFFF)


def teqi(rs, code):
    """REGIMM trap-immediate: its immediate field is a code, not a displacement."""
    return (1 << 26) | (rs << 21) | (0x0C << 16) | (code & 0xFFFF)


def lui(rt, imm):
    return (0x0F << 26) | (rt << 16) | (imm & 0xFFFF)


def ori(rt, rs, imm):
    return (0x0D << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def addu(rd, rs, rt):
    return (rs << 21) | (rt << 16) | (rd << 11) | 0x21


def sc(rt, base, offset=0):
    return (0x38 << 26) | (base << 21) | (rt << 16) | (offset & 0xFFFF)


NOP = 0
SP = 29
RA = 31
V0 = 2
A0 = 4
A1 = 5
A2 = 6
S0 = 16
T9 = 25


class WordImage:
    """Minimal ``read_at_vaddr``/``sec`` surface over a word map.

    ``entry_frame_balance`` and ``analyze.trace_function`` only need these two
    methods, so the fixtures avoid building an ELF container entirely.

    ``data_pointers`` optionally adds the one further surface
    ``analyze.code_pointer_evidence`` reads: a non-code section holding words.
    It stays empty by default, so a fixture that says nothing about data says
    nothing about data -- the evidence census must not invent a pointer table.
    """

    def __init__(self, words, data_pointers=()):
        self.words = dict(words)
        self.reloc = None
        self.data = b"".join(
            struct.pack("<I", value & 0xFFFFFFFF) for value in data_pointers
        )
        self.sections = (
            [dict(nm=".rodata", typ=1, flags=2, addr=0, off=0, size=len(self.data))]
            if self.data else []
        )

    def read_at_vaddr(self, vaddr, n):
        if n != 4 or vaddr % 4 or vaddr not in self.words:
            return None
        return struct.pack("<I", self.words[vaddr] & 0xFFFFFFFF)

    def sec(self, name):
        return None


def image(words, data_pointers=()):
    lo = min(words)
    hi = max(words) + 4
    return WordImage(words, data_pointers), [(lo, hi)]


def emit(base, *words):
    return {base + 4 * i: w for i, w in enumerate(words)}


class FrameBalanceBasicsTests(unittest.TestCase):
    def test_epilogue_in_delay_slot_still_balances(self):
        """The control that a naive walker fails.

        The frame restore lives in the ``jr $ra`` delay slot, which is the
        ordinary MIPS idiom.  A walker that stops at the jump without executing
        its delay instruction reports this balanced callable as a continuation.
        """
        words = emit(
            0x1000,
            addiu(SP, SP, -0x20),   # prologue
            sw(RA, SP, 0x1C),
            lw(RA, SP, 0x1C),
            jr(RA),
            addiu(SP, SP, 0x20),    # epilogue hoisted into the delay slot
        )
        elf, ranges = image(words)
        profile = efb.profile_entry(elf, 0x1000, ranges)
        self.assertEqual(profile.return_deltas, frozenset({0}))
        self.assertEqual(efb.classify(profile), efb.CALLABLE)
        self.assertEqual(profile.frame, 0x20)

    def test_interior_epilogue_is_a_continuation(self):
        """Entering past the prologue releases a frame it never allocated."""
        words = emit(
            0x1000,
            addiu(SP, SP, -0x70),
            sw(RA, SP, 0x6C),
            NOP,
            lw(RA, SP, 0x6C),       # 0x100c: the interior resume PC
            jr(RA),
            addiu(SP, SP, 0x70),
        )
        elf, ranges = image(words)
        owner = efb.profile_entry(elf, 0x1000, ranges)
        resume = efb.profile_entry(elf, 0x100C, ranges)
        self.assertEqual(efb.classify(owner), efb.CALLABLE)
        self.assertEqual(efb.classify(resume), efb.CONTINUATION)
        self.assertEqual(resume.continuation_delta, 0x70)
        self.assertFalse(resume.has_prologue)
        # The owner is exactly 0x70 deep where the continuation begins.
        self.assertEqual(owner.depth_at(0x100C), 0x70)
        self.assertEqual(efb.verify_resume_entry(elf, ranges, 0x100C, 0x1000), [])

    def test_frame_walk_scans_the_span_list_once(self):
        """The walk tests one address per step, so it indexes the spans once.

        Over a plain list each test scanned every span; an image with hundreds of
        owned spans spent most of its entry audit in that scan.
        """

        class ScanCountingSpans(list):
            def __init__(self, spans):
                super().__init__(spans)
                self.scans = 0

            def __iter__(self):
                self.scans += 1
                return super().__iter__()

        words = emit(
            0x1000,
            addiu(SP, SP, -0x20),
            *([NOP] * 64),
            jr(RA),
            addiu(SP, SP, 0x20),
        )
        elf, (span,) = image(words)
        ranges = ScanCountingSpans(
            [span] + [(0x100000 + 0x100 * i, 0x100080 + 0x100 * i) for i in range(300)]
        )
        profile = efb.profile_entry(elf, 0x1000, ranges)
        self.assertEqual(efb.classify(profile), efb.CALLABLE)
        self.assertEqual(ranges.scans, 1)

    def test_address_taken_tiny_leaf_stays_callable(self):
        """A frameless two-instruction leaf is balanced, not a continuation."""
        words = emit(0x1000, jr(RA), addu(V0, A0, 0))
        elf, ranges = image(words)
        profile = efb.profile_entry(elf, 0x1000, ranges)
        self.assertEqual(efb.classify(profile), efb.CALLABLE)
        self.assertFalse(profile.has_prologue)

    def test_unmodelled_sp_write_is_indeterminate_not_guessed(self):
        """A register-computed stack adjustment must not be silently modelled."""
        words = emit(
            0x1000,
            addiu(SP, SP, -0x20),
            addu(SP, SP, A0),       # dynamic adjustment: not modelled
            jr(RA),
            addiu(SP, SP, 0x20),
        )
        elf, ranges = image(words)
        profile = efb.profile_entry(elf, 0x1000, ranges)
        self.assertTrue(profile.unknown_sp)
        self.assertEqual(efb.classify(profile), efb.INDETERMINATE)
        self.assertFalse(profile.balanced)

    def test_branch_likely_nullifies_its_delay_slot_when_not_taken(self):
        """`bnel` skips the delay slot on the not-taken path.

        Both paths must still net zero; a walker that always applies the slot
        reports the fall-through path as unbalanced.
        """
        words = emit(
            0x1000,
            addiu(SP, SP, -0x10),
            (0x15 << 26) | (A0 << 21) | (0 << 16) | 2,  # bnel a0, zero, +2
            addiu(SP, SP, 0x10),                        # slot: taken path only
            jr(RA),                                     # not-taken return
            NOP,
            jr(RA),                                     # taken-path return
            NOP,
        )
        elf, ranges = image(words)
        profile = efb.profile_entry(elf, 0x1000, ranges)
        # Not-taken path never releases the frame, so the two paths disagree.
        self.assertIn(-0x10, profile.return_deltas)
        self.assertIn(0, profile.return_deltas)
        self.assertEqual(efb.classify(profile), efb.INDETERMINATE)

    #: Every MIPS encoding family that nullifies its delay slot, as
    #: (label, word) with a +2 instruction displacement.
    LIKELY_FORMS = (
        ("beql", (0x14 << 26) | (A0 << 21) | 2),
        ("bnel", (0x15 << 26) | (A0 << 21) | 2),
        ("blezl", (0x16 << 26) | (A0 << 21) | 2),
        ("bgtzl", (0x17 << 26) | (A0 << 21) | 2),
        # REGIMM: the likely bit lives in rt, not the opcode.
        ("bltzl", (1 << 26) | (A0 << 21) | (0x02 << 16) | 2),
        ("bgezl", (1 << 26) | (A0 << 21) | (0x03 << 16) | 2),
        ("bltzall", (1 << 26) | (A0 << 21) | (0x12 << 16) | 2),
        ("bgezall", (1 << 26) | (A0 << 21) | (0x13 << 16) | 2),
        # COP1 BC: rt bit 1 is nullify-delay.
        ("bc1fl", (0x11 << 26) | (8 << 21) | (0x02 << 16) | 2),
        ("bc1tl", (0x11 << 26) | (8 << 21) | (0x03 << 16) | 2),
    )

    def test_every_branch_likely_family_nullifies_its_delay_slot(self):
        """REGIMM and COP1 likely forms nullify too, not just opcodes 20-23.

        Missing a family is unsafe in one direction. The not-taken path wrongly
        applies the slot, so a frame release hoisted there is counted on a path
        that never runs it; the two genuinely disagreeing return paths collapse
        to a single value and the entry is reported as a confident ``callable``
        instead of ``indeterminate``. Before this was fixed, six of the ten
        forms below produced exactly that false ``callable``.
        """
        for label, branch in self.LIKELY_FORMS:
            with self.subTest(form=label):
                self.assertTrue(efb.branch_likely(branch), label)
                words = emit(
                    0x1000,
                    addiu(SP, SP, -0x10),
                    branch,
                    addiu(SP, SP, 0x10),   # slot: releases the frame if taken
                    jr(RA),
                    NOP,
                    jr(RA),
                    NOP,
                )
                elf, ranges = image(words)
                profile = efb.profile_entry(elf, 0x1000, ranges)
                self.assertIn(-0x10, profile.return_deltas, label)
                self.assertIn(0, profile.return_deltas, label)
                self.assertEqual(efb.classify(profile), efb.INDETERMINATE, label)

    def test_non_likely_branches_are_not_misreported_as_likely(self):
        """The plain and ``al`` REGIMM/COP1 forms still apply their slot."""
        for label, word in (
            ("bltz", (1 << 26) | (A0 << 21) | (0x00 << 16) | 2),
            ("bgez", (1 << 26) | (A0 << 21) | (0x01 << 16) | 2),
            ("bltzal", (1 << 26) | (A0 << 21) | (0x10 << 16) | 2),
            ("bgezal", (1 << 26) | (A0 << 21) | (0x11 << 16) | 2),
            ("bc1f", (0x11 << 26) | (8 << 21) | (0x00 << 16) | 2),
            ("bc1t", (0x11 << 26) | (8 << 21) | (0x01 << 16) | 2),
            ("beq", (0x04 << 26) | (A0 << 21) | 2),
            ("bne", (0x05 << 26) | (A0 << 21) | 2),
        ):
            with self.subTest(form=label):
                self.assertFalse(efb.branch_likely(word), label)

    def test_every_special_form_writing_sp_is_unmodelled(self):
        """A SPECIAL write to ``$sp`` must be indeterminate, never a silent no-op.

        ``jalr``/``mfhi``/``mflo``/``slt``/``sltu`` write ``rd`` just as the
        shift and arithmetic forms do; treating them as harmless would let the
        walk continue on a stack model it knows to be wrong.
        """
        for fn, label in (
            (0x00, "sll"), (0x01, "movci"), (0x02, "srl"), (0x03, "sra"),
            (0x04, "sllv"), (0x06, "srlv"), (0x07, "srav"), (0x09, "jalr"),
            (0x0A, "movz"), (0x0B, "movn"), (0x10, "mfhi"), (0x12, "mflo"),
            (0x21, "addu"), (0x23, "subu"), (0x25, "or"),
            (0x2A, "slt"), (0x2B, "sltu"),
        ):
            with self.subTest(form=label):
                word = (A0 << 21) | (V0 << 16) | (SP << 11) | fn
                self.assertEqual(efb.sp_effect(word), (0, True), label)

    def test_special_forms_that_do_not_write_rd_stay_modelled(self):
        """``rd`` is a code field for some SPECIAL forms, not a destination.

        ``syscall`` and ``break`` carry a 20-bit code across those bits, so a
        blanket "any SPECIAL with rd == $sp is unknown" rule would manufacture
        indeterminates for particular codes.
        """
        for fn, label in (
            (0x08, "jr"), (0x0C, "syscall"), (0x0D, "break"), (0x11, "mthi"),
            (0x13, "mtlo"), (0x18, "mult"), (0x1A, "div"),
        ):
            with self.subTest(form=label):
                self.assertEqual(efb.sp_effect((SP << 11) | fn), (0, False), label)

    def test_unlinked_jalr_zero_rd_is_tail_transfer_not_returning_call(self):
        """jalr $rs, $zero (rd=0) is jr $rs, not a returning call that falls through.

        Treating jalr $rs, $zero as a returning call causes the walker to
        fall through into adjacent code, adopting a foreign jr $ra and falsely
        claiming callable ownership over that return path.
        """
        words = emit(
            0x1000,
            addiu(SP, SP, -0x20),   # 0x1000
            sw(RA, SP, 0x1C),       # 0x1004
            jalr(T9, 0),            # 0x1008 jalr $t9, $zero -> jr $t9 (tail transfer)
            addiu(SP, SP, 0x20),    # 0x100c delay slot
            addiu(SP, SP, -0x10),   # 0x1010 adjacent function 2
            jr(RA),                 # 0x1014 adjacent function return
            addiu(SP, SP, 0x10),    # 0x1018
        )
        elf, ranges = image(words)
        profile = efb.profile_entry(elf, 0x1000, ranges)
        self.assertNotIn(0x1014, profile.depths)
        self.assertIn(0, profile.tail_deltas)
        self.assertEqual(profile.return_deltas, frozenset())
        self.assertEqual(efb.classify(profile), efb.INDETERMINATE)

    def test_inline_syscall_continues_to_epilogue_like_trace_function(self):
        """An inline syscall returns to pc+4, matching analyze.trace_function."""
        syscall_word = 0x0C
        words = emit(
            0x1000,
            addiu(SP, SP, -0x20),   # 0x1000 prologue
            sw(RA, SP, 0x1C),       # 0x1004
            syscall_word,           # 0x1008 inline syscall
            lw(RA, SP, 0x1C),       # 0x100c epilogue after syscall
            jr(RA),                 # 0x1010
            addiu(SP, SP, 0x20),    # 0x1014
        )
        elf, ranges = image(words)
        covered, calls = set(), set()
        analyze.trace_function(elf, 0x1000, ranges, covered, calls, {0x1000})
        self.assertIn(0x1010, covered)
        profile = efb.profile_entry(elf, 0x1000, ranges)
        self.assertEqual(profile.return_deltas, frozenset({0}))
        self.assertEqual(efb.classify(profile), efb.CALLABLE)

    def test_all_sp_writing_encodings_are_marked_unknown(self):
        """Every instruction whose GPR destination is $sp (except addiu $sp,$sp,imm) is unknown."""
        for label, word in (
            ("slti $sp", (0x0A << 26) | (A0 << 21) | (SP << 16) | 1),
            ("sltiu $sp", (0x0B << 26) | (A0 << 21) | (SP << 16) | 1),
            ("lwl $sp", (0x22 << 26) | (A0 << 21) | (SP << 16)),
            ("lwr $sp", (0x26 << 26) | (A0 << 21) | (SP << 16)),
            ("ll $sp", (0x30 << 26) | (A0 << 21) | (SP << 16)),
            ("sc $sp", (0x38 << 26) | (A0 << 21) | (SP << 16)),
            ("clz $sp", (A0 << 21) | (SP << 11) | 0x16),
            ("clo $sp", (A0 << 21) | (SP << 11) | 0x17),
            ("max $sp", (A0 << 21) | (V0 << 16) | (SP << 11) | 0x2C),
            ("min $sp", (A0 << 21) | (V0 << 16) | (SP << 11) | 0x2D),
            ("ext $sp", (0x1F << 26) | (A0 << 21) | (SP << 16) | 0x00),
            ("ins $sp", (0x1F << 26) | (A0 << 21) | (SP << 16) | 0x04),
            ("seb/wsbh $sp", (0x1F << 26) | (A0 << 16) | (SP << 11) | 0x20),
            ("mfc1 $sp", (0x11 << 26) | (0x00 << 21) | (SP << 16)),
            ("cfc1 $sp", (0x11 << 26) | (0x02 << 21) | (SP << 16)),
            ("mfv $sp", (0x12 << 26) | (0x03 << 21) | (SP << 16)),
            ("mfvc $sp", (0x12 << 26) | (0x03 << 21) | (SP << 16) | 0x80),
        ):
            with self.subTest(form=label):
                self.assertEqual(efb.sp_effect(word), (0, True), label)

    def test_cop0_moves_drop_only_the_path_that_writes_sp(self):
        entry = 0x08804000
        for form, word, writes_sp in (
            ("mfc0 $sp,$14", 0x401D7000, True),
            ("mtc0 $sp,$14", 0x409D7000, False),
            ("mfc0 $v0,$14", 0x40027000, False),
        ):
            with self.subTest(form=form):
                elf, ranges = image(emit(entry, word, jr(RA), NOP))
                profile = efb.profile_exact_paths(elf, entry, ranges)
                self.assertEqual(profile.return_deltas, frozenset() if writes_sp else {0})
                self.assertEqual(profile.unknown_sp, writes_sp)
                self.assertEqual(efb.sp_effect(word), (0, writes_sp))

    def test_vfpu_moves_to_the_vfpu_leave_sp_untouched(self):
        """mtv and mtvc (COP2 rs 7) read rt and write no general register."""
        for label, word in (
            ("mtv $sp", (0x12 << 26) | (0x07 << 21) | (SP << 16)),
            ("mtvc $sp", (0x12 << 26) | (0x07 << 21) | (SP << 16) | 0x80),
        ):
            with self.subTest(form=label):
                self.assertEqual(efb.sp_effect(word), (0, False), label)

    def test_unconditional_branch_synonyms_do_not_invent_fallthrough(self):
        """beql $0,$0 and bgez/bgezl $0 have no fall-through path."""
        for label, br_word in (
            ("beql $zero, $zero", (0x14 << 26) | 3),
            ("bgez $zero", (1 << 26) | (0x01 << 16) | 3),
            ("bgezl $zero", (1 << 26) | (0x03 << 16) | 3),
        ):
            with self.subTest(form=label):
                words = emit(
                    0x1000,
                    addiu(SP, SP, -0x20),   # 0x1000
                    sw(RA, SP, 0x1C),       # 0x1004
                    br_word,                # 0x1008 -> 0x1018 (always taken)
                    NOP,                    # 0x100c delay slot
                    jr(RA),                 # 0x1010 unreachable padding / next function
                    NOP,                    # 0x1014 would record -0x20 if fallen into
                    lw(RA, SP, 0x1C),       # 0x1018 real epilogue
                    jr(RA),                 # 0x101c
                    addiu(SP, SP, 0x20),    # 0x1020
                )
                elf, ranges = image(words)
                self.assertTrue(analyze.is_hard_terminator(br_word), label)
                self.assertEqual(analyze.branch_kind(br_word), analyze.BRANCH_UNCOND, label)
                profile = efb.profile_entry(elf, 0x1000, ranges)
                self.assertEqual(profile.return_deltas, frozenset({0}), label)
                self.assertEqual(efb.classify(profile), efb.CALLABLE, label)


class SharedTailOwnershipTests(unittest.TestCase):
    """Multiple owners must not be silently reduced to one."""

    def _shared_tail_image(self, owner_b_frame, owner_b_extra=None):
        tail = 0x1200
        owner_a = emit(
            0x1000,
            addiu(SP, SP, -0x20),
            sw(RA, SP, 0x1C),
            j(tail),
            NOP,
        )
        body_b = [addiu(SP, SP, -owner_b_frame), sw(RA, SP, 0x0C)]
        if owner_b_extra:
            body_b.append(addiu(SP, SP, -owner_b_extra))
        body_b += [j(tail), NOP]
        owner_b = emit(0x1100, *body_b)
        shared = emit(
            tail,
            lw(RA, SP, 0x1C),
            jr(RA),
            addiu(SP, SP, 0x20),
        )
        return image({**owner_a, **owner_b, **shared}), tail

    def test_shared_tail_with_matching_depth_has_compatible_owners(self):
        """Two owners at the same depth are an ordinary shared tail."""
        (elf, ranges), tail = self._shared_tail_image(0x20)
        callables = {0x1000, 0x1100}
        owners = efb.find_frame_owners(elf, tail, ranges, callables)
        self.assertEqual(set(owners), callables)
        self.assertEqual(set(owners.values()), {0x20})
        self.assertEqual(efb.verify_resume_entry(elf, ranges, tail, 0x1000), [])

    def test_owner_at_a_mismatched_depth_is_excluded_not_silently_chosen(self):
        """A shared tail with a fixed release admits only one owner depth.

        Owner B reaches the tail 0x30 deep while the tail releases only 0x20,
        so owner B cannot balance -- which is the point: a candidate whose depth
        disagrees with the tail is *rejected*, never silently accepted as the
        owner.  This is also why the ``INCOMPATIBLE MULTIPLE OWNERS`` stop
        cannot fire for a fixed-release tail: every balanced owner is
        necessarily at the released depth, so all discovered owners agree.  The
        stop remains as a guard for path-dependent or indeterminate tails.
        """
        (elf, ranges), tail = self._shared_tail_image(0x20, owner_b_extra=0x10)
        owners = efb.find_frame_owners(elf, tail, ranges, {0x1000, 0x1100})
        self.assertEqual(owners, {0x1000: 0x20})
        self.assertNotIn(0x1100, owners)
        problems = efb.verify_resume_entry(elf, ranges, tail, 0x1100)
        self.assertTrue(
            any("not a balanced callable" in p for p in problems), problems
        )

    def test_owner_covers_distinguishes_reaching_from_adjacency(self):
        (elf, ranges), tail = self._shared_tail_image(0x20)
        self.assertTrue(efb.owner_covers(elf, 0x1000, tail, ranges, {0x1000, 0x1100}))
        # An address that is merely nearby is not covered.
        self.assertFalse(efb.owner_covers(elf, 0x1000, 0x1100, ranges, {0x1000, 0x1100}))


class JumpTableEntryTests(unittest.TestCase):
    """Switch landing pads are interior PCs, not fresh callables."""

    def _switch_image(self):
        owner = 0x1000
        case_a = 0x1020
        case_b = 0x1030
        callee = 0x1100
        words = {}
        words.update(emit(
            owner,
            addiu(SP, SP, -0x40),   # 0x1000
            sw(RA, SP, 0x3C),       # 0x1004
            bne(A0, 0, 5),          # 0x1008: bounds check -> 0x1020
            NOP,                    # 0x100c
            jr(T9),                 # 0x1010: computed switch dispatch
            NOP,                    # 0x1014
            NOP,                    # 0x1018
            NOP,                    # 0x101c
        ))
        words.update(emit(
            case_a,
            addiu(V0, 0, 1),        # 0x1020
            b(2),                   # 0x1024 -> 0x1030
            NOP,                    # 0x1028
            NOP,                    # 0x102c
        ))
        words.update(emit(
            case_b,
            lw(RA, SP, 0x3C),       # 0x1030: the shared epilogue
            jr(RA),                 # 0x1034
            addiu(SP, SP, 0x40),    # 0x1038
        ))
        words.update(emit(
            callee,
            addiu(SP, SP, -0x10),   # a genuine callable, reached by jalr
            addiu(V0, 0, 9),
            jr(RA),
            addiu(SP, SP, 0x10),
        ))
        return image(words), owner, case_a, case_b, callee

    def test_jump_table_landing_pads_classify_as_continuations(self):
        (elf, ranges), owner, case_a, case_b, _ = self._switch_image()
        for pad in (case_a, case_b):
            profile = efb.profile_entry(elf, pad, ranges)
            self.assertEqual(
                efb.classify(profile), efb.CONTINUATION,
                f"pad 0x{pad:08x} should not carry the callable contract",
            )
            self.assertEqual(profile.continuation_delta, 0x40)
            self.assertFalse(profile.has_prologue)

    def test_jump_table_owner_is_balanced_and_covers_its_pads(self):
        (elf, ranges), owner, case_a, case_b, _ = self._switch_image()
        profile = efb.profile_entry(elf, owner, ranges)
        self.assertEqual(efb.classify(profile), efb.CALLABLE)
        # The owner reaches its pads by fall-through past the computed jump,
        # at exactly the depth each pad releases.
        for pad in (case_a, case_b):
            self.assertEqual(profile.depth_at(pad), 0x40)
            self.assertEqual(efb.verify_resume_entry(elf, ranges, pad, owner), [])

    def test_indirectly_called_function_stays_callable(self):
        """`resumable != indirect`: an indirect call target is not a resume entry."""
        (elf, ranges), _, _, _, callee = self._switch_image()
        profile = efb.profile_entry(elf, callee, ranges)
        self.assertEqual(efb.classify(profile), efb.CALLABLE)


class ResumeVerificationTests(unittest.TestCase):
    """`verify_resume_entry` must reject a wrong declaration, not pass it."""

    def _pair(self, resume_release=0x70):
        words = emit(
            0x1000,
            addiu(SP, SP, -0x70),
            sw(RA, SP, 0x6C),
            NOP,
            lw(RA, SP, 0x6C),       # 0x100c
            jr(RA),
            addiu(SP, SP, resume_release),
        )
        return image(words)

    def test_correct_pair_reports_no_problems(self):
        elf, ranges = self._pair()
        self.assertEqual(efb.verify_resume_entry(elf, ranges, 0x100C, 0x1000), [])

    def test_release_not_matching_owner_depth_is_reported(self):
        elf, ranges = self._pair(resume_release=0x30)
        problems = efb.verify_resume_entry(elf, ranges, 0x100C, 0x1000)
        self.assertTrue(any("only 0x70 deep there" in p for p in problems), problems)

    def test_resume_with_its_own_prologue_is_rejected(self):
        words = emit(
            0x1000,
            addiu(SP, SP, -0x20),
            NOP,
            jr(RA),
            addiu(SP, SP, 0x20),
        )
        words.update(emit(
            0x1100,
            addiu(SP, SP, -0x10),   # a real prologue: this is a callable
            jr(RA),
            addiu(SP, SP, 0x10),
        ))
        elf, ranges = image(words)
        problems = efb.verify_resume_entry(elf, ranges, 0x1100, 0x1000)
        self.assertTrue(
            any("own frame prologue" in p for p in problems), problems
        )

    def test_owner_that_never_reaches_the_resume_is_reported(self):
        words = emit(
            0x1000,
            addiu(SP, SP, -0x20),
            jr(RA),
            addiu(SP, SP, 0x20),
        )
        words.update(emit(
            0x1100,
            lw(RA, SP, 0x1C),
            jr(RA),
            addiu(SP, SP, 0x20),
        ))
        elf, ranges = image(words)
        problems = efb.verify_resume_entry(elf, ranges, 0x1100, 0x1000)
        self.assertTrue(any("never reaches" in p for p in problems), problems)

    def test_indeterminate_owner_is_not_silently_accepted(self):
        words = emit(
            0x1000,
            addiu(SP, SP, -0x70),
            addu(SP, SP, A0),       # unmodelled $sp write
            lw(RA, SP, 0x6C),
            jr(RA),
            addiu(SP, SP, 0x70),
        )
        elf, ranges = image(words)
        problems = efb.verify_resume_entry(elf, ranges, 0x1008, 0x1000)
        self.assertTrue(any("indeterminate" in p for p in problems), problems)


class DirectJumpAuditTests(unittest.TestCase):
    """Only one-way owner edges earn the direct-j resume contract."""

    def _one_way_tail(self):
        owner = 0x1000
        resume = 0x1010
        words = emit(
            owner,
            addiu(SP, SP, -0x20),
            sw(RA, SP, 0x1C),
            j(resume),
            NOP,
            lw(RA, SP, 0x1C),
            addiu(SP, SP, 0x20),
            jr(RA),
            NOP,
        )
        return image(words), {owner, resume}, owner, resume

    def test_one_way_direct_j_shared_tail_is_decisive(self):
        (elf, ranges), starts, owner, resume = self._one_way_tail()
        records = efb.audit_direct_j_candidates(elf, starts, ranges)
        self.assertEqual(len(records), 1)
        candidate = records[0]
        self.assertEqual(candidate.addr, resume)
        self.assertEqual(candidate.classification, efb.CONTINUATION)
        self.assertEqual(candidate.owners, (owner,))
        self.assertEqual(candidate.sources, (owner + 8,))
        self.assertEqual(
            efb.direct_j_resume_owners(elf, starts, ranges),
            {resume: owner},
        )

    def test_backwards_direct_j_loop_remains_ambiguous(self):
        owner = 0x1000
        resume = 0x1010
        words = emit(
            owner,
            addiu(SP, SP, -0x20),
            sw(RA, SP, 0x1C),
            j(resume),
            NOP,
            # The target has a return path, but its fall-through path loops
            # back to the incoming owner edge.  That is an interior loop
            # label, not evidence for a separately dispatchable resume.
            bne(A0, 0, 3),
            NOP,
            j(owner + 8),
            NOP,
            lw(RA, SP, 0x1C),
            addiu(SP, SP, 0x20),
            jr(RA),
            NOP,
        )
        elf, ranges = image(words)
        records = efb.audit_direct_j_candidates(elf, {owner, resume}, ranges)
        self.assertEqual(len(records), 1)
        candidate = records[0]
        self.assertEqual(candidate.classification, efb.AMBIGUOUS)
        self.assertIn("loop/back-edge", candidate.reason)
        self.assertEqual(efb.direct_j_resume_owners(elf, {owner, resume}, ranges), {})

    def test_owner_reaching_target_without_direct_source_is_ambiguous(self):
        owner = 0x1000
        resume = 0x1010
        foreign = 0x2000
        words = emit(
            owner,
            addiu(SP, SP, -0x20),
            sw(RA, SP, 0x1C),
            NOP,
            NOP,
            lw(RA, SP, 0x1C),
            addiu(SP, SP, 0x20),
            jr(RA),
            NOP,
        )
        words.update(emit(
            foreign,
            j(resume),
            NOP,
        ))
        elf, ranges = image(words)
        records = efb.audit_direct_j_candidates(
            elf, {owner, resume}, ranges
        )
        self.assertEqual(len(records), 1)
        self.assertEqual(records[0].classification, efb.AMBIGUOUS)
        self.assertIn("direct-j source", records[0].reason)

    def test_prologue_bearing_positive_delta_is_not_a_resume(self):
        owner = 0x1000
        target = 0x1010
        words = emit(
            owner,
            addiu(SP, SP, -0x20),
            sw(RA, SP, 0x1C),
            j(target),
            NOP,
            addiu(SP, SP, -0x10),
            lw(RA, SP, 0x1C),
            addiu(SP, SP, 0x20),
            jr(RA),
            NOP,
        )
        elf, ranges = image(words)
        records = efb.audit_direct_j_candidates(elf, {owner, target}, ranges)
        self.assertEqual(len(records), 1)
        candidate = records[0]
        self.assertEqual(candidate.classification, efb.AMBIGUOUS)
        self.assertIn("frame prologue", candidate.reason)
        self.assertEqual(efb.direct_j_resume_owners(elf, {owner, target}, ranges), {})

    def test_callable_direct_j_target_is_outside_the_continuation_slice(self):
        owner = 0x1000
        target = 0x1010
        words = emit(
            owner,
            j(target),
            NOP,
            addiu(SP, SP, -0x10),
            jr(RA),
            addiu(SP, SP, 0x10),
        )
        elf, ranges = image(words)
        self.assertEqual(
            efb.audit_direct_j_candidates(elf, {owner, target}, ranges),
            (),
        )

    def test_second_owner_beyond_window_or_above_stops_direct_j_promotion(self):
        """Direct-j owner resolution must be image-wide, not truncated to [addr-0x8000, addr)."""
        owner_low = 0x1000
        resume = 0x1100
        owner_high = 0x1200
        words = {}
        words.update(emit(
            owner_low,
            addiu(SP, SP, -0x20),
            sw(RA, SP, 0x1C),
            j(resume),
            NOP,
        ))
        words.update(emit(
            resume,
            lw(RA, SP, 0x1C),
            addiu(SP, SP, 0x20),
            jr(RA),
            NOP,
        ))
        words.update(emit(
            owner_high,
            addiu(SP, SP, -0x20),
            sw(RA, SP, 0x1C),
            b(-0x81),  # 0x1208 -> 0x1008 (reaches the j source from above resume)
            NOP,
        ))
        elf = WordImage(words)
        ranges = [(0x1000, 0x1300)]
        records = efb.audit_direct_j_candidates(
            elf, {owner_low, resume, owner_high}, ranges
        )
        self.assertEqual(len(records), 1)
        self.assertEqual(records[0].classification, efb.AMBIGUOUS)
        self.assertIn("multiple balanced owners", records[0].reason)

    def test_direct_j_call_or_address_taken_target_is_ambiguous(self):
        """A jal target or address-taken target cannot be promoted to resume-only via direct-j."""
        (elf, ranges), starts, owner, resume = self._one_way_tail()
        words_jal = dict(elf.words)
        words_jal.update(emit(0x2000, jal(resume), NOP))
        elf_jal, ranges_jal = image(words_jal)
        rec_jal = efb.audit_direct_j_candidates(elf_jal, starts, ranges_jal)[0]
        self.assertEqual(rec_jal.classification, efb.AMBIGUOUS)
        self.assertIn("call evidence", rec_jal.reason)

        elf_data, ranges_data = image(elf.words, data_pointers=(resume,))
        rec_data = efb.audit_direct_j_candidates(elf_data, starts, ranges_data)[0]
        self.assertEqual(rec_data.classification, efb.AMBIGUOUS)
        self.assertIn("address-taken evidence", rec_data.reason)

    def test_address_taken_in_a_delay_slot_is_ambiguous(self):
        """An `la` finished in a call's delay slot is address-taken evidence too.

        It is how a compiler passes a callback: the high half ahead of the call, the
        low half in its delay slot. The target stays a callable entry; only a low
        half that comes after the slot leaves the one-way tail a resume.
        """
        (elf, ranges), starts, owner, resume = self._one_way_tail()
        sink = 0x2010
        for name, transfer in (("jal", jal(sink)), ("jalr", jalr(T9)), ("j", j(sink))):
            with self.subTest(name):
                words = dict(elf.words)
                words.update(emit(
                    0x2000, lui(A1, 0), transfer, addiu(A1, A1, resume), NOP, jr(RA), NOP,
                ))
                taken, taken_ranges = image(words)
                record = efb.audit_direct_j_candidates(taken, starts, taken_ranges)[0]
                self.assertEqual(record.addr, resume)
                self.assertEqual(record.classification, efb.AMBIGUOUS)
                self.assertIn("address-taken evidence (address-taken-constant)", record.reason)
                self.assertEqual(efb.direct_j_resume_owners(taken, starts, taken_ranges), {})

                words.update(emit(0x2008, NOP, addiu(A1, A1, resume)))
                apart, apart_ranges = image(words)
                self.assertEqual(
                    efb.direct_j_resume_owners(apart, starts, apart_ranges), {resume: owner})


class JumpRegionBoundaryTests(unittest.TestCase):
    def test_trace_edge_census_and_call_evidence_use_the_pc_plus_four_region(self):
        source, target = 0x0FFFFFFC, 0x10000004
        jump_elf, jump_ranges = image(emit(source, j(target), NOP, jr(RA), NOP))

        profile = efb.profile_entry(jump_elf, source, jump_ranges)
        self.assertEqual(profile.depth_at(target), 0)
        self.assertEqual(profile.return_deltas, {0})

        covered = set()
        analyze.trace_function(jump_elf, source, jump_ranges, covered, set(), set())
        self.assertIn(target, covered)
        self.assertEqual(analyze.direct_j_edges(jump_elf, jump_ranges), {target: (source,)})

        # A target past the link address still needs the PC+4 region, but is an ordinary call.
        callee = 0x1000000C
        call_elf, call_ranges = image(emit(source, jal(callee), NOP, jr(RA), NOP, jr(RA), NOP))
        evidence = analyze.code_pointer_evidence(call_elf, call_ranges)
        self.assertEqual(evidence["jal"], {callee})

        # The crossed-region link address itself is a PC read, not a callable seed.
        pc_read_elf, pc_read_ranges = image(emit(source, jal(target), NOP, jr(RA), NOP))
        pc_read_evidence = analyze.code_pointer_evidence(pc_read_elf, pc_read_ranges)
        self.assertEqual(pc_read_evidence["jal"], set())

    def test_codegen_emits_the_transfer_into_the_pc_plus_four_region(self):
        # The analyzer traces and seeds 0x10000004 for this `j`; codegen must emit the
        # transfer to that same function, not to 0x00000004 in the jump's own region.
        import codegen
        source, target = 0x0FFFFFFC, 0x10000004
        self.assertEqual(codegen.jump_target(source, j(target)), target)
        jump_elf, jump_ranges = image(emit(source, j(target), NOP, jr(RA), NOP))
        text = "\n".join(codegen.emit_function(jump_elf, source, jump_ranges, {source, target}))
        self.assertIn(f"{target:08x}", text)
        self.assertNotIn("00000004", text)


class TraceLookupReuseTests(unittest.TestCase):
    def test_trace_computes_stub_and_file_executable_lookups_once(self):
        words = emit(
            0x1000,
            jal(0x3000), NOP,
            jal(0x3004), NOP,
            bne(A0, 0, 2), NOP,
            j(0x1028), NOP,
            j(0x1030), NOP,
            NOP, NOP,
            jr(RA), NOP,
            jr(RA), NOP,
        )
        elf, ranges = image(words)
        sec_calls = []
        real_sec = elf.sec

        def counted_sec(name):
            sec_calls.append(name)
            return real_sec(name)

        elf.sec = counted_sec
        file_range_calls = []
        real_file_ranges = analyze._file_backed_exec_ranges

        def counted_file_ranges(image):
            file_range_calls.append(image)
            return real_file_ranges(image)

        with unittest.mock.patch.object(analyze, "_file_backed_exec_ranges",
                                        side_effect=counted_file_ranges):
            analyze.trace_function(elf, 0x1000, ranges, set(), set(), set())

        self.assertEqual(
            {"stub-section lookups": sec_calls, "file-range lookups": file_range_calls},
            {"stub-section lookups": [".sceStub.text"], "file-range lookups": [elf]},
        )


class DataSectionSeedTests(unittest.TestCase):
    def test_pointer_table_seed_does_not_run_the_code_word_census(self):
        elf, ranges = image(emit(0x1000, jr(RA), NOP), data_pointers=(0x1000,))
        discovery = SimpleNamespace(
            elf=elf,
            ranges=ranges,
            file_exec_ranges=[],
            relocated=None,
            hc=set(),
            in_text=lambda address: analyze.in_ranges(address, ranges),
        )
        read_words = analyze._iter_code_words

        with unittest.mock.patch.object(analyze, "_iter_code_words", wraps=read_words) as census:
            analyze._seed_function_pointer_tables(discovery, None)

        self.assertEqual(census.call_count, 0)
        self.assertIn(0x1000, discovery.hc)


class TraceFunctionTerminatorTests(unittest.TestCase):
    def test_direct_jump_outside_ranges_stops_after_its_delay_slot(self):
        words = emit(0x1000, j(0x2000), NOP, addiu(SP, SP, -0x20), jr(RA), NOP)
        elf, ranges = image(words)
        covered = set()

        analyze.trace_function(elf, 0x1000, ranges, covered, set(), set())

        self.assertEqual(covered, {0x1000, 0x1004})

    def test_jalr_with_zero_destination_stops_after_its_delay_slot(self):
        words = emit(0x1000, jalr(T9, rd=0), NOP, addiu(SP, SP, -0x20), jr(RA), NOP)
        elf, ranges = image(words)
        covered = set()

        analyze.trace_function(elf, 0x1000, ranges, covered, set(), set())

        self.assertEqual(covered, {0x1000, 0x1004})

    def test_vfpu_branch_traces_its_target_after_the_return_path(self):
        words = emit(0x1000, bvt(4), NOP, jr(RA), NOP, NOP,
                     addiu(SP, SP, -0x20), jr(RA), NOP)
        elf, ranges = image(words)
        covered = set()

        analyze.trace_function(elf, 0x1000, ranges, covered, set(), set())

        self.assertIn(0x1014, covered)

    def test_vfpu_branch_ends_the_materialization_straight_line_run(self):
        words = emit(0x1000, lui(T9, 0), bvt(4), NOP, addiu(T9, T9, 0x1010),
                     jr(RA), NOP, jr(RA), NOP)
        elf, ranges = image(words)
        read_word = elf.read_at_vaddr

        def read(address, size):
            if size == 4:
                return read_word(address, size)
            if size <= 0 or size % 4:
                return None
            parts = [read_word(at, 4) for at in range(address, address + size, 4)]
            return b"".join(parts) if all(part is not None for part in parts) else None

        elf.read_at_vaddr = read
        discovery = SimpleNamespace(
            elf=elf,
            ranges=ranges,
            file_exec_ranges=[],
            relocated=None,
            jumps=None,
            hc=set(),
            noisy=set(),
            jtails=set(),
            cfg_gate=False,
            in_text=lambda address: analyze.in_ranges(address, ranges),
            shadow=frozenset(),
            materialized={},
        )

        analyze._seed_address_materializations(discovery)

        self.assertNotIn(0x1010, discovery.hc)


class BranchEdgeCensusTests(unittest.TestCase):
    """The edge census must report what the encoding says, and nothing else."""

    def test_kinds_are_distinguished(self):
        words = emit(
            0x1000,
            bne(A0, 0, 3),          # 0x1000 -> 0x1010, conditional
            NOP,
            b(2),                   # 0x1008 -> 0x1014, unconditional idiom
            NOP,
            bgezal(A0, 1),          # 0x1010 -> 0x1018, a call
            NOP,
            NOP,
            NOP,
        )
        elf, ranges = image(words)
        edges = analyze.direct_branch_edges(elf, ranges)
        self.assertEqual(edges[0x1010], ((0x1000, analyze.BRANCH_COND),))
        self.assertEqual(edges[0x1014], ((0x1008, analyze.BRANCH_UNCOND),))
        self.assertEqual(edges[0x1018], ((0x1010, analyze.BRANCH_LINK),))

    def test_regimm_trap_immediate_is_not_decoded_as_a_branch(self):
        """A trap code is not a displacement.

        ``analyze.trace_function`` treats every REGIMM word as a branch, which
        is harmless there -- it only over-explores. Carrying that imprecision
        into the evidence census would be different in kind: it would report an
        incoming control-flow edge that does not exist, and an entry-role proof
        built on a fabricated predecessor is worse than no proof.
        """
        words = emit(0x1000, teqi(A0, 3), NOP, NOP, NOP, NOP)
        elf, ranges = image(words)
        self.assertIsNone(analyze.branch_target(0x1000, teqi(A0, 3)))
        self.assertEqual(analyze.direct_branch_edges(elf, ranges), {})
        # The same displacement in a real REGIMM branch *is* an edge.
        self.assertEqual(analyze.branch_target(0x1000, bgez(A0, 3)), 0x1010)

    def test_out_of_range_targets_are_not_reported(self):
        words = emit(0x1000, bne(A0, 0, -0x100), NOP, NOP)
        elf, ranges = image(words)
        self.assertEqual(analyze.direct_branch_edges(elf, ranges), {})

    def test_targets_filter_restricts_without_changing_the_scan(self):
        words = emit(0x1000, bne(A0, 0, 3), NOP, NOP, NOP, NOP, NOP)
        elf, ranges = image(words)
        self.assertIn(0x1010, analyze.direct_branch_edges(elf, ranges))
        self.assertEqual(
            analyze.direct_branch_edges(elf, ranges, targets={0x1234}), {}
        )


def delay_slot_link_cases(base):
    pc, target = base + 4, base + 0x18
    return (
        ("jal-ra", jal(target), RA, False),
        ("jal-a1", jal(target), A1, True),
        ("jalr-s0", jalr(T9, S0), S0, False),
        ("jalr-zero", jalr(T9, 0), RA, True),
        ("bgezal-taken", regimm_link(0x11, 0, pc, target), RA, False),
        ("bltzal-untaken", regimm_link(0x10, 0, pc, target), RA, False),
        ("bgezall-taken", regimm_link(0x13, 0, pc, target), RA, False),
        ("bal-pc-read", regimm_link(0x11, 0, pc, pc + 8), RA, False),
        ("bgez-no-link", regimm_link(0x01, 0, pc, target), RA, True),
        ("bgezal-a1", regimm_link(0x11, 0, pc, target), A1, True),
    )


class CodePointerEvidenceTests(unittest.TestCase):
    """Each provenance kind must be reported apart from the others."""

    def test_jal_and_linking_branch_targets_are_separate_kinds(self):
        words = emit(
            0x1000,
            jal(0x1020),
            NOP,
            bgezal(A0, 5),          # 0x1008 -> 0x1020 as well
            NOP,
        )
        words.update(emit(0x1020, jr(RA), NOP))
        elf, ranges = image(words)
        evidence = analyze.code_pointer_evidence(elf, ranges)
        self.assertIn(0x1020, evidence["jal"])
        self.assertIn(0x1020, evidence["branch-link"])
        self.assertEqual(evidence["immediate"], frozenset())
        self.assertEqual(evidence["data"], frozenset())

    def test_la_materialized_pointer_is_immediate_evidence(self):
        words = emit(0x1000, lui(T9, 0), addiu(T9, T9, 0x1010), NOP, NOP, NOP)
        elf, ranges = image(words)
        evidence = analyze.code_pointer_evidence(elf, ranges)
        self.assertIn(0x1010, evidence["immediate"])

    def test_chained_la_tracks_the_completed_value_in_the_destination(self):
        base = 0x08800000
        words = emit(base, lui(A0, 0x0880), addiu(A0, A0, 0x10), addiu(5, A0, 0x40))
        elf, _ranges = image(words)
        evidence = analyze.code_pointer_evidence(elf, [(base, base + 0x100)])
        self.assertIn(base + 0x50, evidence["immediate"])
        self.assertNotIn(base + 0x40, evidence["immediate"])

    #: Every control transfer with a delay slot, by name: the calls, the jumps and the
    #: branches, conditional, unconditional, likely and linking.
    TRANSFERS = (
        ("jal", jal(0x1020)),
        ("jalr", jalr(T9)),
        ("j", j(0x1020)),
        ("jr", jr(T9)),
        ("bne", bne(A0, 0, 5)),
        ("b", b(5)),
        ("bnel", bnel(A0, 0, 5)),
        ("bgezal", bgezal(A0, 5)),
    )

    def immediate(self, *code):
        """The `immediate` evidence of ``code`` at 0x1000, ahead of a leaf at 0x1020."""
        words = {address: NOP for address in range(0x1000, 0x1020, 4)}
        words.update(emit(0x1000, *code))
        words.update(emit(0x1020, jr(RA), NOP))
        elf, ranges = image(words)
        return analyze.code_pointer_evidence(elf, ranges)["immediate"]

    def test_a_transfer_between_the_halves_breaks_the_pair(self):
        """The high half does not survive a control-flow edge.

        The delay slot still belongs to the run the transfer ends, so the pair is
        broken only for a low half that comes after the slot.
        """
        for name, transfer in self.TRANSFERS:
            with self.subTest(name):
                self.assertEqual(
                    self.immediate(lui(A1, 0), transfer, NOP, addiu(A1, A1, 0x1020)),
                    frozenset(),
                )

    def test_la_low_half_in_a_delay_slot_is_immediate_evidence(self):
        """`lui a1, hi; jal f; addiu a1, a1, lo` hands f a code pointer.

        The slot executes before the transfer takes effect, so the `la` is complete
        there, and the analyzer's sweep makes its target an entry on exactly this
        evidence (`_seed_address_materializations`). The census used to drop its
        high halves at the transfer, one word early, and so reported no evidence for
        an entry the analyzer had made from it.
        """
        for name, transfer in self.TRANSFERS:
            for low_name, low in (("addiu", addiu(A1, A1, 0x1020)),
                                  ("ori", ori(A1, A1, 0x1020))):
                with self.subTest(transfer=name, low=low_name):
                    self.assertEqual(
                        self.immediate(lui(A1, 0), transfer, low),
                        frozenset({0x1020}),
                    )

    def test_immediate_evidence_respects_links_written_before_the_slot(self):
        # The executable-looking 0x1020 comes from the old high half.
        # A real link overwrites that half before the delayed add or OR.
        for name, transfer, register, preserves_high in delay_slot_link_cases(0x1000):
            for low in (addiu, ori):
                with self.subTest(transfer=name, low=low.__name__):
                    self.assertEqual(
                        self.immediate(lui(register, 0), transfer, low(register, register, 0x1020)),
                        frozenset({0x1020}) if preserves_high else frozenset(),
                    )

    def test_only_what_the_delay_slot_wrote_outlives_the_transfer(self):
        for name, transfer in self.TRANSFERS:
            with self.subTest(transfer=name, slot="lui"):
                # A high half written in the slot pairs with a low half after it.
                self.assertEqual(
                    self.immediate(transfer, lui(S0, 0), addiu(S0, S0, 0x1020)),
                    frozenset({0x1020}),
                )
            with self.subTest(transfer=name, slot="la"):
                # The address the slot completed is the base of a chained `addiu`;
                # the high half in a2, which the slot did not write, is gone.
                self.assertEqual(
                    self.immediate(
                        lui(A1, 0), lui(A2, 0), transfer, addiu(A1, A1, 0x1000),
                        addiu(A0, A1, 0x20), addiu(A2, A2, 0x1010),
                    ),
                    frozenset({0x1000, 0x1020}),
                )

    def test_a_transfer_in_a_delay_slot_has_no_slot_of_its_own(self):
        """`jal; b; addiu`: the word after the first slot starts a new run."""
        for name, transfer in self.TRANSFERS:
            with self.subTest(name):
                self.assertEqual(
                    self.immediate(lui(A1, 0), jal(0x1020), transfer, addiu(A1, A1, 0x1020)),
                    frozenset(),
                )

    def test_a_transfer_that_ends_its_range_has_no_delay_slot(self):
        """The word after a range's last transfer is not that transfer's delay slot."""
        words = emit(0x1000, lui(A1, 0), jal(0x2008))
        words.update(emit(0x2000, addiu(A1, A1, 0x2008), NOP, jr(RA), NOP))
        elf = WordImage(words)
        evidence = analyze.code_pointer_evidence(elf, [(0x1000, 0x1008), (0x2000, 0x2010)])
        self.assertEqual(evidence["immediate"], frozenset())

    def test_code_pointer_in_a_data_section_is_data_evidence(self):
        words = emit(0x1000, jr(RA), NOP, NOP, NOP)
        elf, ranges = image(words, data_pointers=(0x1008,))
        evidence = analyze.code_pointer_evidence(elf, ranges)
        self.assertIn(0x1008, evidence["data"])

    def test_an_image_without_data_sections_reports_no_data_pointers(self):
        words = emit(0x1000, jr(RA), NOP)
        elf, ranges = image(words)
        self.assertEqual(analyze.code_pointer_evidence(elf, ranges)["data"],
                         frozenset())


class AddressMaterializationTests(unittest.TestCase):
    BASE = 0x08800000
    END = BASE + 0x100

    def discovery(self, instructions):
        words = {address: NOP for address in range(self.BASE, self.END, 4)}
        words.update(instructions)
        elf = WordImage(words)
        read_word = elf.read_at_vaddr

        def read(address, size):
            if size == 4:
                return read_word(address, size)
            if size <= 0 or size % 4:
                return None
            parts = [read_word(at, 4) for at in range(address, address + size, 4)]
            return b"".join(parts) if all(part is not None for part in parts) else None

        elf.read_at_vaddr = read
        ranges = [(self.BASE, self.END)]
        return SimpleNamespace(
            elf=elf,
            ranges=ranges,
            file_exec_ranges=[],
            relocated=None,
            jumps=None,
            hc=set(),
            noisy=set(),
            jtails=set(),
            cfg_gate=False,
            in_text=lambda address: analyze.in_ranges(address, ranges),
            shadow=frozenset(),
            materialized={},
        )

    def test_a_link_destination_does_not_seed_an_entry_from_its_old_high_half(self):
        base, leaf = self.BASE, self.BASE + 0x60
        for name, transfer, register, preserves_high in delay_slot_link_cases(base):
            for low in (addiu, ori):
                with self.subTest(transfer=name, low=low.__name__):
                    discovery = self.discovery({
                        base: lui(register, base >> 16),
                        base + 4: transfer,
                        base + 8: low(register, register, leaf & 0xFFFF),
                        leaf: jr(RA),
                    })
                    analyze._seed_address_materializations(discovery)
                    self.assertEqual(leaf in discovery.hc, preserves_high)

    def test_chained_la_tracks_the_completed_value_not_the_stale_high_half(self):
        base = self.BASE
        discovery = self.discovery({
            base: lui(A0, 0x0880),
            base + 4: addiu(A0, A0, 0x10),
            base + 8: addiu(5, A0, 0x40),
        })

        analyze._seed_address_materializations(discovery)

        self.assertIn(base + 0x10, discovery.materialized)
        self.assertNotIn(base + 0x40, discovery.materialized)

    def test_addu_does_not_copy_a_tracked_register_over_an_unknown_operand(self):
        base = self.BASE
        discovery = self.discovery({
            base: lui(A0, 0x0880),
            base + 4: addu(5, A0, 8),
            base + 8: addiu(6, 5, 0x50),
        })

        analyze._seed_address_materializations(discovery)

        self.assertNotIn(base + 0x50, discovery.materialized)

    def test_jalr_uses_the_table_target_before_replacing_its_link_register(self):
        base, table, leaf = self.BASE, self.BASE + 0x80, self.BASE + 0x40
        discovery = self.discovery({
            base: lui(T9, base >> 16),
            base + 4: lw(T9, T9, table & 0xFFFF),
            base + 8: jalr(T9, T9),
            leaf: jr(RA),
            table: leaf,
        })

        analyze._seed_address_materializations(discovery)

        self.assertIn(leaf, discovery.hc)

    def test_gas_switch_table_expansion_seeds_the_table_entries(self):
        # `lw v0, T(idx)` expands to lui at, %hi(T); addu at, at, idx; lw v0, %lo(T)(at):
        # the table address is hi + lo whatever the index holds.
        base, table, at, index = self.BASE, self.BASE + 0x80, 1, 8
        discovery = self.discovery({
            base: lui(at, 0x0880),
            base + 4: addu(at, at, index),
            base + 8: lw(V0, at, 0x80),
            base + 12: jr(V0),
            table: base + 0x40,
            table + 4: base + 0x50,
        })

        analyze._seed_address_materializations(discovery)

        self.assertLessEqual({base + 0x40, base + 0x50}, discovery.hc)

    def test_la_then_sw_reads_the_vtable_at_the_completed_address(self):
        base, vtable, s0 = self.BASE, self.BASE + 0x80, 16
        discovery = self.discovery({
            base: lui(A0, 0x0880),
            base + 4: addiu(A0, A0, 0x80),
            base + 8: sw(A0, s0, 0),
            vtable: base + 0x40,
            vtable + 4: base + 0x50,
        })

        analyze._seed_address_materializations(discovery)

        self.assertLessEqual({base + 0x40, base + 0x50}, discovery.hc)

    def test_materialization_scan_does_not_dump_ranges_to_stderr(self):
        discovery = self.discovery({self.BASE: lui(A0, 0x0880)})
        output = io.StringIO()

        with contextlib.redirect_stderr(output):
            analyze._seed_address_materializations(discovery)

        self.assertEqual(output.getvalue(), "")


class ScWriteTests(unittest.TestCase):
    def test_sc_invalidates_a_constant_call_argument(self):
        target = 0x1040
        words = emit(
            0x1000,
            lui(A0, 0), addiu(A0, A0, 0x1010),
            lui(5, 0), addiu(5, 5, 0x1020),
            sc(A0, 16), jal(target), NOP,
        )
        elf, _ranges = image(words)

        arguments = list(analyze._constant_arguments_at_calls(elf, set(words), None))

        self.assertEqual(arguments, [])


class DirectBranchAuditTests(unittest.TestCase):
    """The conditional-branch slice of #51.

    Every case starts from one provable fixture and changes exactly one word.
    That structure is the point: a rule is only shown to be load-bearing if the
    verdict flips when the single fact it inspects flips, with the rest of the
    proof untouched.
    """

    OWNER = 0x1000
    RESUME = 0x1018

    def base_words(self):
        """An if/else join inside one framed callable.

        The join has both a forward conditional-branch predecessor and a linear
        fall-in predecessor, which is the ordinary shape a branch target takes
        and the shape the direct-``j`` slice never had to consider.
        """
        return emit(
            self.OWNER,
            addiu(SP, SP, -0x20),   # 0x1000 prologue
            sw(RA, SP, 0x1C),       # 0x1004
            bne(A0, 0, 3),          # 0x1008 -> 0x1018, forward
            NOP,                    # 0x100c delay slot
            addiu(V0, 0, 1),        # 0x1010 else-body
            NOP,                    # 0x1014 falls into the join
            lw(RA, SP, 0x1C),       # 0x1018 the join / resume PC
            jr(RA),                 # 0x101c
            addiu(SP, SP, 0x20),    # 0x1020 epilogue in the delay slot
        )

    def audit(self, words, starts=None, data_pointers=()):
        elf, ranges = image(words, data_pointers)
        starts = {self.OWNER, self.RESUME} if starts is None else starts
        records = efb.audit_direct_branch_candidates(elf, starts, ranges)
        return elf, ranges, records

    def only(self, records, addr=None):
        addr = self.RESUME if addr is None else addr
        matching = [r for r in records if r.addr == addr]
        self.assertEqual(len(matching), 1, records)
        return matching[0]

    # ---- the provable base case -------------------------------------------

    def test_forward_branch_join_inside_one_owner_is_decisive(self):
        _, _, records = self.audit(self.base_words())
        candidate = self.only(records)
        self.assertEqual(candidate.classification, efb.CONTINUATION)
        self.assertEqual(candidate.role, efb.CONTINUATION)
        self.assertEqual(candidate.owners, (self.OWNER,))
        self.assertEqual(candidate.continuation_delta, 0x20)
        self.assertEqual(candidate.contradictions, ())
        self.assertEqual(candidate.source_pcs, (0x1008,))

    def test_the_owner_extent_actually_covers_the_promoted_target(self):
        """The extent tie, asserted positively.

        A promoted target must lie inside the owner's *recovered function
        boundary*, not merely on a stack walk through it.  The negative side of
        this check is unreachable while B3 and B5 hold -- ``trace_function``
        only stops at a foreign start that has a prologue or is a call target,
        and both are already excluded -- so it is the one rule the mutation
        sweep cannot kill.  Assert the property that is reachable instead.
        """
        elf, ranges = image(self.base_words())
        self.assertTrue(efb.owner_covers(
            elf, self.OWNER, self.RESUME, ranges, {self.OWNER, self.RESUME}
        ))

    def test_projection_matches_the_audit(self):
        elf, ranges = image(self.base_words())
        self.assertEqual(
            efb.direct_branch_resume_owners(
                elf, {self.OWNER, self.RESUME}, ranges
            ),
            {self.RESUME: self.OWNER},
        )

    def assert_flips(self, words, fragment, starts=None, data_pointers=()):
        """The mutated image must be ambiguous *for the stated reason*."""
        _, _, records = self.audit(words, starts, data_pointers)
        candidate = self.only(records)
        self.assertEqual(candidate.classification, efb.AMBIGUOUS, candidate.reason)
        self.assertIn(fragment, candidate.reason)
        return candidate

    # ---- B4 / B5: the call vetoes -----------------------------------------

    def test_linking_branch_source_is_not_continuation_evidence(self):
        """B4. ``bgezal`` is a call wearing a branch encoding."""
        words = self.base_words()
        words[0x1008] = bgezal(A0, 3)
        candidate = self.assert_flips(words, "call evidence")
        self.assertIn("linking-branch-source", candidate.contradictions)
        self.assertIn("linking-branch-target", candidate.contradictions)

    def test_the_link_veto_is_what_stops_the_linking_branch(self):
        """Mutation control for B4/B5.

        With the linking ``rt`` selectors emptied, the same word is read as an
        ordinary conditional branch and the candidate is promoted. That is the
        proof that the veto -- not some other rule -- is doing the work.
        """
        words = self.base_words()
        words[0x1008] = bgezal(A0, 3)
        with unittest.mock.patch.object(analyze, "REGIMM_LINK_RT", frozenset()):
            _, _, records = self.audit(words)
        self.assertEqual(self.only(records).classification, efb.CONTINUATION)

    def test_direct_jal_target_is_not_continuation_evidence(self):
        """B5. A ``jal`` anywhere proves a fresh-call entry on some path."""
        words = self.base_words()
        words.update(emit(0x2000, jal(self.RESUME), NOP))
        candidate = self.assert_flips(words, "call evidence")
        self.assertEqual(candidate.contradictions, ("direct-jal-target",))

    # ---- B3: the target's own prologue ------------------------------------

    def test_target_with_its_own_prologue_is_not_a_resume(self):
        """B3. A positive return delta is not by itself a resume signature.

        This target allocates 0x10 and releases 0x30, so it nets +0x20 and
        classifies as a continuation by stack role alone -- while its first
        instruction is the callable contract.  Every other rule is satisfied
        here, including the owner and depth checks, so only B3 stops it.
        """
        words = emit(
            self.OWNER,
            addiu(SP, SP, -0x20),   # 0x1000
            sw(RA, SP, 0x1C),       # 0x1004
            bne(A0, 0, 3),          # 0x1008 -> 0x1018
            NOP,                    # 0x100c
            addiu(V0, 0, 1),        # 0x1010
            NOP,                    # 0x1014
            addiu(SP, SP, -0x10),   # 0x1018 candidate: its own prologue
            lw(RA, SP, 0x2C),       # 0x101c
            jr(RA),                 # 0x1020
            addiu(SP, SP, 0x30),    # 0x1024
        )
        elf, ranges = image(words)
        target = efb.profile_entry(elf, self.RESUME, ranges)
        self.assertEqual(efb.classify(target), efb.CONTINUATION)
        self.assertTrue(target.has_prologue)
        self.assertTrue(efb.profile_entry(elf, self.OWNER, ranges).balanced)
        self.assert_flips(words, "target has its own frame prologue")

    # ---- B6: address-taken ------------------------------------------------

    def test_address_taken_constant_leaves_the_candidate_ambiguous(self):
        """B6. An `la` of the address means an indirect dispatch may exist."""
        words = self.base_words()
        words.update(emit(0x2000, lui(T9, 0), addiu(T9, T9, self.RESUME), NOP))
        candidate = self.assert_flips(words, "address-taken evidence")
        self.assertEqual(candidate.contradictions, ("address-taken-constant",))

    def test_address_taken_in_a_delay_slot_leaves_the_candidate_ambiguous(self):
        """B6. The `la` may finish in the delay slot of the call it is an argument of."""
        words = self.base_words()
        words.update(emit(
            0x2000, lui(A1, 0), jal(0x2010), addiu(A1, A1, self.RESUME), NOP, jr(RA), NOP,
        ))
        candidate = self.assert_flips(words, "address-taken evidence")
        self.assertEqual(candidate.contradictions, ("address-taken-constant",))
        # One word later the pair is broken, and the join is the owner's resume again.
        words.update(emit(0x2008, NOP, addiu(A1, A1, self.RESUME)))
        _, _, records = self.audit(words)
        self.assertEqual(self.only(records).classification, efb.CONTINUATION)

    def test_code_pointer_in_data_leaves_the_candidate_ambiguous(self):
        """B6. A jump table, vtable or callback array is the same problem.

        The entry may well be an interior continuation, but the incoming
        contract of whatever reads that table is not visible here, so the
        address is left unchanged rather than promoted on a guess.
        """
        candidate = self.assert_flips(
            self.base_words(), "address-taken evidence",
            data_pointers=(self.RESUME,),
        )
        self.assertEqual(candidate.contradictions, ("code-pointer-in-data",))

    def test_an_unrelated_data_pointer_does_not_veto(self):
        """Mutation control for B6: only the candidate's own address counts."""
        _, _, records = self.audit(self.base_words(), data_pointers=(0x1010,))
        self.assertEqual(self.only(records).classification, efb.CONTINUATION)

    # ---- B7: delay-slot structure -----------------------------------------

    def test_a_target_that_is_a_delay_slot_is_not_an_entry(self):
        """B7. ``b`` at 0x1014 makes 0x1018 its delay slot, not a boundary."""
        words = self.base_words()
        words[0x1014] = b(1)
        self.assert_flips(words, "delay slot of a hard terminator")

    def test_the_delay_slot_veto_is_load_bearing(self):
        """Mutation control for B7."""
        words = self.base_words()
        words[0x1014] = b(1)
        with unittest.mock.patch.object(
            efb, "is_hard_terminator", lambda word: False
        ):
            _, _, records = self.audit(words)
        self.assertEqual(self.only(records).classification, efb.CONTINUATION)

    # ---- B8 / B9: loops ---------------------------------------------------

    def test_backward_branch_source_is_a_loop_header(self):
        """B8. Every loop compiles to a backward conditional branch."""
        words = emit(
            self.OWNER,
            addiu(SP, SP, -0x20),   # 0x1000
            sw(RA, SP, 0x1C),       # 0x1004
            NOP,                    # 0x1008
            NOP,                    # 0x100c
            addiu(V0, 0, 1),        # 0x1010
            NOP,                    # 0x1014
            lw(RA, SP, 0x1C),       # 0x1018 loop header / candidate
            bne(A0, 0, -2),         # 0x101c -> 0x1018, backward
            NOP,                    # 0x1020
            jr(RA),                 # 0x1024
            addiu(SP, SP, 0x20),    # 0x1028
        )
        self.assert_flips(words, "a loop header has no single resume contract")

    def test_forward_edge_that_closes_a_cycle_is_ambiguous(self):
        """B9. A forward branch can still be a loop entry.

        The source is below the target, so B8 says nothing; the target's own
        CFG reaching that source is what exposes the cycle.
        """
        words = emit(
            self.OWNER,
            addiu(SP, SP, -0x20),   # 0x1000
            sw(RA, SP, 0x1C),       # 0x1004
            bne(A0, 0, 3),          # 0x1008 -> 0x1018, forward
            NOP,                    # 0x100c
            addiu(V0, 0, 1),        # 0x1010
            NOP,                    # 0x1014
            bgez(A0, -5),           # 0x1018 candidate; -> 0x1008, back onto the source
            NOP,                    # 0x101c
            lw(RA, SP, 0x1C),       # 0x1020
            jr(RA),                 # 0x1024
            addiu(SP, SP, 0x20),    # 0x1028
        )
        self.assert_flips(words, "closes a loop rather than entering a tail")

    # ---- B13: every direct predecessor, not only the branch ones ----------

    def test_a_foreign_direct_j_predecessor_blocks_the_branch_proof(self):
        """B13. A branch edge selects the candidate; it does not prove it.

        The owner's forward branch into the join is exactly the base case, and
        on its own it would be decisive.  A second body reaches the same address
        by direct ``j``, which makes it a shared tail with more than one
        reaching owner -- so the branch edge is now evidence about one incoming
        path out of two.  This is the case the first version of this audit
        promoted wrongly, and the direct-``j`` slice had already declined the
        same addresses for the same reason.
        """
        words = self.base_words()
        words.update(emit(0x0F00, j(self.RESUME), NOP))
        candidate = self.assert_flips(words, "does not reach source")
        self.assertIn((0x0F00, efb.EDGE_J), candidate.sources)
        self.assertEqual(candidate.owners, (self.OWNER,))

    def test_an_in_owner_direct_j_makes_the_analyzer_truncate_the_owner(self):
        """The extent check, and why it is a live rule rather than a backstop.

        The extra ``j`` predecessor sits *inside* the owner, so B11 is satisfied
        and every stack-level rule passes.  ``trace_function`` nevertheless
        treats a ``j`` whose target is an analyzer start as a **tail call** and
        stops there, so the owner's recovered extent does not contain the
        target at all.  Promoting it would assert an interior continuation of a
        function the analyzer does not believe contains it, and the two
        decisions would disagree in the generated code.
        """
        words = emit(
            self.OWNER,
            addiu(SP, SP, -0x20),   # 0x1000
            sw(RA, SP, 0x1C),       # 0x1004
            bne(A0, 0, 3),          # 0x1008 -> 0x1018
            NOP,                    # 0x100c
            j(self.RESUME),         # 0x1010 -> 0x1018, from inside the owner
            NOP,                    # 0x1014
            lw(RA, SP, 0x1C),       # 0x1018 candidate
            jr(RA),                 # 0x101c
            addiu(SP, SP, 0x20),    # 0x1020
        )
        elf, ranges = image(words)
        # Every stack-level fact is in order ...
        owner = efb.profile_entry(elf, self.OWNER, ranges)
        self.assertTrue(owner.balanced)
        self.assertEqual(owner.depth_at(self.RESUME), 0x20)
        self.assertEqual(owner.depth_at(0x1010), 0x20)
        # ... but the analyzer's own boundary decision is not.
        self.assertFalse(efb.owner_covers(
            elf, self.OWNER, self.RESUME, ranges, {self.OWNER, self.RESUME}
        ))
        candidate = self.assert_flips(words, "recovered extent does not cover it")
        self.assertIn((0x1010, efb.EDGE_J), candidate.sources)

    def test_a_backward_direct_j_predecessor_is_a_loop_edge(self):
        """B13 composes with B8: the union is what B8 ranges over."""
        words = emit(
            self.OWNER,
            addiu(SP, SP, -0x20),   # 0x1000
            sw(RA, SP, 0x1C),       # 0x1004
            bne(A0, 0, 3),          # 0x1008 -> 0x1018, forward
            NOP,                    # 0x100c
            addiu(V0, 0, 1),        # 0x1010
            NOP,                    # 0x1014
            lw(RA, SP, 0x1C),       # 0x1018 candidate
            bne(A0, 0, 3),          # 0x101c -> 0x102c, skipping the back-edge
            NOP,                    # 0x1020
            j(self.RESUME),         # 0x1024 -> 0x1018, backward
            NOP,                    # 0x1028
            jr(RA),                 # 0x102c
            addiu(SP, SP, 0x20),    # 0x1030
        )
        self.assert_flips(words, "a loop header has no single resume contract")

    # ---- B10 / B11: owners and depth --------------------------------------

    def test_two_balanced_owners_reaching_the_target_stop_the_promotion(self):
        """B10. A second owner is a reason to stop, not to pick one."""
        words = self.base_words()
        # A second framed callable that falls through into the same join.
        words.update(emit(
            0x0F00,
            addiu(SP, SP, -0x20),   # 0x0f00 prologue, same frame
            sw(RA, SP, 0x1C),       # 0x0f04
            b(0x43),                # 0x0f08 -> 0x1018, the shared join
            NOP,                    # 0x0f0c
        ))
        candidate = self.assert_flips(
            words, "multiple balanced owners",
            starts={self.OWNER, self.RESUME, 0x0F00},
        )
        self.assertEqual(candidate.owners, ())

    def test_owner_reaching_the_target_at_two_depths_cannot_be_an_owner(self):
        """B11, and why two of its branches are guards rather than live paths.

        An owner that reaches a fixed-release target at two different depths
        cannot balance on both paths, so it is excluded from the owner index
        before the depth comparison is ever reached -- the same shape the
        existing ``INCOMPATIBLE MULTIPLE OWNERS`` note records for shared tails.
        The ``depth is None`` and ``depth != release`` branches are therefore
        retained as guards for path-dependent tails, and the *reachable*
        property is asserted here instead: such an owner is dropped and named,
        never silently chosen.
        """
        words = emit(
            self.OWNER,
            addiu(SP, SP, -0x20),   # 0x1000
            bne(A0, 0, 4),          # 0x1004 -> 0x1018 arriving 0x20 deep
            NOP,                    # 0x1008
            addiu(SP, SP, -0x10),   # 0x100c fall-through deepens by 0x10 ...
            NOP,                    # 0x1010
            NOP,                    # 0x1014 ... so it arrives 0x30 deep
            lw(RA, SP, 0x1C),       # 0x1018 candidate
            jr(RA),                 # 0x101c
            addiu(SP, SP, 0x20),    # 0x1020
        )
        elf, ranges = image(words)
        owner = efb.profile_entry(elf, self.OWNER, ranges)
        self.assertIsNone(owner.depth_at(self.RESUME))
        self.assertFalse(owner.balanced)
        self.assertEqual(
            efb.index_frame_owners(
                elf, {self.OWNER, self.RESUME}, ranges, {self.RESUME}
            ),
            {self.RESUME: {}},
        )
        self.assert_flips(words, "no balanced framed callable reaches the target")

    def test_owner_that_does_not_reach_a_source_is_ambiguous(self):
        """B11. A cross-boundary edge is not owned by this analysis."""
        words = emit(
            self.OWNER,
            addiu(SP, SP, -0x20),   # 0x1000
            sw(RA, SP, 0x1C),       # 0x1004
            NOP,                    # 0x1008
            NOP,                    # 0x100c
            NOP,                    # 0x1010
            NOP,                    # 0x1014
            lw(RA, SP, 0x1C),       # 0x1018 candidate
            jr(RA),                 # 0x101c
            addiu(SP, SP, 0x20),    # 0x1020
        )
        # A foreign block below the owner branches into its interior.
        words.update(emit(0x0F00, bne(A0, 0, 0x45), NOP))
        self.assert_flips(
            words, "does not reach source",
            starts={self.OWNER, self.RESUME},
        )

    # ---- B12: the fall-in predecessor -------------------------------------

    def fall_in_words(self):
        """An owner that branches over a block which falls into the candidate.

        The owner's only edge to the join is the unconditional branch at 0x1008,
        which has no fall-through, so 0x1010/0x1014 belong to some other body --
        yet 0x1014 still runs into the candidate linearly.  The direct-``j``
        slice never met this shape: a promoted ``j`` target is preceded by a
        hard terminator, so it has no linear predecessor at all.
        """
        return emit(
            self.OWNER,
            addiu(SP, SP, -0x20),   # 0x1000
            sw(RA, SP, 0x1C),       # 0x1004
            b(3),                   # 0x1008 -> 0x1018, and no fall-through
            NOP,                    # 0x100c delay slot
            addiu(V0, 0, 7),        # 0x1010 foreign block, not a terminator
            NOP,                    # 0x1014 foreign, falls into the candidate
            lw(RA, SP, 0x1C),       # 0x1018 candidate
            jr(RA),                 # 0x101c
            addiu(SP, SP, 0x20),    # 0x1020
        )

    def test_fall_in_from_outside_the_owner_is_ambiguous(self):
        """B12. An incoming linear path the proven owner does not have."""
        candidate = self.assert_flips(self.fall_in_words(), "can be fallen into")
        self.assertEqual(candidate.owners, (self.OWNER,))

    def test_the_fall_in_rule_is_what_stops_it(self):
        """Mutation control for B12.

        One word changes: the foreign block now ends in a hard terminator, so
        nothing can fall into the candidate and the owner's branch is its only
        incoming edge.  ``jr`` rather than ``j`` deliberately -- a ``j`` here
        would add a direct predecessor outside the owner and B13 would stop it
        for a different reason, which would not isolate B12.
        """
        words = self.fall_in_words()
        words[0x1010] = jr(RA)
        _, _, records = self.audit(words)
        self.assertEqual(self.only(records).classification, efb.CONTINUATION)

    def test_fall_in_after_jal_or_branch_in_same_owner_stays_continuation(self):
        """B12 must check the instruction start at addr-8 when addr-4 is its delay slot."""
        words_jal = self.base_words()
        words_jal[0x1010] = jal(0x2000)
        words_jal[0x1014] = NOP
        _, _, records_jal = self.audit(words_jal)
        self.assertEqual(self.only(records_jal).classification, efb.CONTINUATION)

        words_br = self.base_words()
        words_br[0x1010] = bne(A0, V0, 1)  # 0x1010 -> 0x1018, delay slot at 0x1014 falls into 0x1018
        words_br[0x1014] = NOP
        _, _, records_br = self.audit(words_br)
        self.assertEqual(self.only(records_br).classification, efb.CONTINUATION)

    # ---- B2: stack role ---------------------------------------------------

    def test_balanced_branch_target_is_reported_a_callable_boundary(self):
        """A positive finding, distinct from `ambiguous`."""
        words = emit(
            self.OWNER,
            addiu(SP, SP, -0x20),   # 0x1000
            bne(A0, 0, 4),          # 0x1004 -> 0x1018
            NOP,                    # 0x1008
            NOP,                    # 0x100c
            jr(RA),                 # 0x1010 the owner's own return
            addiu(SP, SP, 0x20),    # 0x1014
            jr(RA),                 # 0x1018 a balanced frameless leaf
            NOP,                    # 0x101c
        )
        _, _, records = self.audit(words)
        candidate = self.only(records)
        self.assertEqual(candidate.classification, efb.CALLABLE_BOUNDARY)
        self.assertEqual(candidate.role, efb.CALLABLE)
        self.assertEqual(candidate.owners, ())

    def test_indeterminate_stack_role_is_ambiguous_not_promoted(self):
        """B2. The role check runs before any owner is looked for."""
        words = self.base_words()
        words[self.RESUME] = addu(SP, SP, A0)   # unmodelled $sp write
        candidate = self.assert_flips(words, "stack role is indeterminate")
        self.assertEqual(candidate.role, efb.INDETERMINATE)

    # ---- branch-likely: the delay-slot model is load-bearing ---------------

    def test_branch_likely_owner_stays_provable(self):
        """The taken path executes the slot; the not-taken path nullifies it."""
        words = emit(
            self.OWNER,
            addiu(SP, SP, -0x20),   # 0x1000
            sw(RA, SP, 0x1C),       # 0x1004
            bnel(A0, 0, 3),         # 0x1008 -> 0x1018
            NOP,                    # 0x100c nullified when not taken
            addiu(V0, 0, 1),        # 0x1010
            NOP,                    # 0x1014
            lw(RA, SP, 0x1C),       # 0x1018 candidate
            jr(RA),                 # 0x101c
            addiu(SP, SP, 0x20),    # 0x1020
        )
        _, _, records = self.audit(words)
        self.assertEqual(self.only(records).classification, efb.CONTINUATION)

    def likely_slot_words(self):
        """A ``$sp`` adjustment hoisted into a branch-likely delay slot.

        The taken path executes the slot and arrives 0x30 deep; the not-taken
        path nullifies it and arrives 0x20 deep.  Since the candidate releases a
        fixed 0x30, the owner's two return paths genuinely disagree and it is
        not a balanced callable -- so there is no owner and nothing to promote.
        """
        return emit(
            self.OWNER,
            addiu(SP, SP, -0x20),   # 0x1000
            sw(RA, SP, 0x1C),       # 0x1004
            bnel(A0, 0, 3),         # 0x1008 -> 0x1018
            addiu(SP, SP, -0x10),   # 0x100c taken-path-only adjustment
            addiu(V0, 0, 1),        # 0x1010
            NOP,                    # 0x1014
            lw(RA, SP, 0x1C),       # 0x1018 candidate, releases 0x30
            jr(RA),                 # 0x101c
            addiu(SP, SP, 0x30),    # 0x1020
        )

    def test_nullified_likely_slot_keeps_the_owner_honestly_unbalanced(self):
        words = self.likely_slot_words()
        elf, ranges = image(words)
        owner = efb.profile_entry(elf, self.OWNER, ranges)
        self.assertEqual(owner.return_deltas, frozenset({0, 0x10}))
        self.assertFalse(owner.balanced)
        self.assert_flips(words, "no balanced framed callable reaches the target")

    def test_ignoring_likely_nullification_manufactures_a_false_owner(self):
        """Mutation: the delay-slot model is what prevents a wrong promotion.

        With nullification ignored, both paths apply the slot, both arrive 0x30
        deep, the two return deltas collapse to zero, and the owner looks
        balanced at exactly the depth the candidate releases.  The audit then
        promotes an entry whose owner does not actually have one stack contract.
        That is the concrete cost of getting delay slots wrong here, and it is
        why the likely families are enumerated rather than approximated.
        """
        words = self.likely_slot_words()
        with unittest.mock.patch.object(efb, "branch_likely", lambda word: False):
            elf, ranges = image(words)
            self.assertTrue(efb.profile_entry(elf, self.OWNER, ranges).balanced)
            records = efb.audit_direct_branch_candidates(
                elf, {self.OWNER, self.RESUME}, ranges
            )
        candidate = self.only(records)
        self.assertEqual(candidate.classification, efb.CONTINUATION)
        self.assertEqual(candidate.continuation_delta, 0x30)


class RefusedBranchEncodingTests(unittest.TestCase):
    """A reserved branch encoding must not be walked as straight-line code."""

    def test_forged_branch_encodings_make_the_entry_unknown_not_callable(self):
        # The taken path of the bne reaches a reserved branch encoding whose
        # successor is undefined. The not-taken path returns balanced, and so does
        # the straight-line walk of the forged word, so a walker that ignores the
        # encoding reports a confident callable. The entry must come out unknown.
        forged = {
            "blez with nonzero rt": (0x06 << 26) | (A0 << 21) | (1 << 16) | 1,
            "bgtzl with nonzero rt": (0x17 << 26) | (A0 << 21) | (1 << 16) | 1,
        }
        for label, branch in forged.items():
            with self.subTest(encoding=label):
                words = emit(
                    0x1000,
                    addiu(SP, SP, -0x20),
                    bne(A0, 0, 3),       # 0x1004: taken target 0x1014
                    NOP,                 # 0x1008: delay slot
                    jr(RA),              # 0x100c: not-taken return, balanced
                    addiu(SP, SP, 0x20),
                    branch,              # 0x1014: reserved encoding
                    NOP,                 # 0x1018: delay slot
                    jr(RA),              # 0x101c: straight-line return, balanced
                    addiu(SP, SP, 0x20),
                )
                elf, ranges = image(words)
                profile = efb.profile_entry(elf, 0x1000, ranges)
                self.assertTrue(profile.unknown_sp)
                self.assertEqual(efb.classify(profile), efb.INDETERMINATE)


def regimm_link(selector, rs, here, target):
    """A linking REGIMM branch at ``here``: 0x10 bltzal, 0x11 bgezal, 0x12/0x13 likely."""
    return (1 << 26) | (rs << 21) | (selector << 16) | (((target - here - 4) >> 2) & 0xFFFF)


class LinkedBranchCallTests(unittest.TestCase):
    """#968: one answer to "is this linking branch a call?" for every walker."""

    CALLER, LEAF, TAIL, LEAKY = 0x1000, 0x1100, 0x1200, 0x1300

    def words(self):
        words = {}
        words.update(emit(self.LEAF, jr(RA), NOP))                       # balanced callee
        words.update(emit(self.TAIL,                                     # releases 0x10
                          addu(A0, RA, 0), lw(RA, SP, 0), jr(RA), addiu(SP, SP, 0x10)))
        words.update(emit(self.LEAKY, addiu(SP, SP, -8), jr(RA), NOP))  # leaks 8
        return words

    def test_the_predicate_calls_every_target_but_the_pc_read_and_a_continuation(self):
        here = self.CALLER
        cases = (
            ("bal to a balanced leaf", regimm_link(0x11, 0, here, self.LEAF), True),
            ("bltzal to a balanced leaf", regimm_link(0x10, A0, here, self.LEAF), True),
            ("bgezall to a balanced leaf", regimm_link(0x13, A0, here, self.LEAF), True),
            ("bal to a frame leak", regimm_link(0x11, 0, here, self.LEAKY), True),
            ("bal outside the ranges", regimm_link(0x11, 0, here, 0x8000), True),
            ("bal .+8 reads the PC", regimm_link(0x11, 0, here, here + 8), False),
            ("bal to a continuation", regimm_link(0x11, 0, here, self.TAIL), False),
            ("bgez is not linking", bgez(0, 0x3F), False),
            ("teqi is not a branch", teqi(0, 0x3F), False),
        )
        words = self.words()
        elf = WordImage(words)
        ranges = [(self.LEAF, self.LEAKY + 12)]
        for label, word, expected in cases:
            with self.subTest(label):
                self.assertIs(efb.linked_branch_is_call(elf, here, word, ranges), expected)
        self.assertEqual(efb.linked_target_role(elf, self.TAIL, ranges), efb.CONTINUATION)

    def test_only_an_always_taken_branch_to_a_continuation_is_a_jump(self):
        """#3585: such a branch never reaches its link; every other one may."""
        here = self.CALLER
        cases = (
            ("bal to a continuation", regimm_link(0x11, 0, here, self.TAIL), True),
            ("bgezall $zero to a continuation", regimm_link(0x13, 0, here, self.TAIL), True),
            ("bgezal a0 to a continuation", regimm_link(0x11, A0, here, self.TAIL), False),
            ("bltzal $zero to a continuation", regimm_link(0x10, 0, here, self.TAIL), False),
            ("bltzall $zero to a continuation", regimm_link(0x12, 0, here, self.TAIL), False),
            ("bal to a balanced leaf", regimm_link(0x11, 0, here, self.LEAF), False),
            ("bal to a frame leak", regimm_link(0x11, 0, here, self.LEAKY), False),
            ("bal outside the ranges", regimm_link(0x11, 0, here, 0x8000), False),
            ("bal .+8 reads the PC", regimm_link(0x11, 0, here, here + 8), False),
            ("bgez $zero is not linking", bgez(0, 0x3F), False),
        )
        elf = WordImage(self.words())
        ranges = [(self.LEAF, self.LEAKY + 12)]
        for label, word, expected in cases:
            with self.subTest(label):
                self.assertIs(efb.linked_branch_is_jump(elf, here, word, ranges), expected)
        # A target whose role the walk cannot establish is called, so the branch keeps its link.
        self.assertIs(efb.linked_branch_is_jump(
            elf, here, regimm_link(0x11, 0, here, self.TAIL), [(self.TAIL, self.TAIL + 8)]), False)

    def test_the_caller_of_a_called_leaf_is_balanced(self):
        """The issue #968 caller. Before: the walk followed the leaf's ``jr $ra``
        inside the caller's frame and reported ``{-0x10, 0}``, i.e. indeterminate."""
        words = emit(
            0x1010,
            addiu(SP, SP, -0x10), sw(RA, SP, 0),
            regimm_link(0x11, 0, 0x1018, 0x1030), NOP,
            addiu(V0, V0, 10), lw(RA, SP, 0), jr(RA), addiu(SP, SP, 0x10),
            addiu(V0, V0, 1), jr(RA), NOP,
        )
        elf, ranges = image(words)
        profile = efb.profile_entry(elf, 0x1010, ranges)
        self.assertEqual(profile.return_deltas, frozenset({0}))
        self.assertNotIn(0x1030, profile.depths, "the callee is not part of the caller")
        self.assertEqual(efb.classify(profile), efb.CALLABLE)

    def test_a_likely_linked_call_annuls_its_slot_only_when_not_taken(self):
        """Taken: the slot releases the frame (0). Not taken: annulled (-0x10). The
        frame-leaking callee (-8) is never walked as part of the caller."""
        words = self.words()
        words.update(emit(
            self.CALLER,
            addiu(SP, SP, -0x10),
            regimm_link(0x13, A0, self.CALLER + 4, self.LEAKY),  # bgezall
            addiu(SP, SP, 0x10),
            jr(RA), NOP,
        ))
        elf = WordImage(words)
        ranges = [(self.CALLER, self.CALLER + 0x14), (self.LEAF, self.LEAKY + 12)]
        profile = efb.profile_entry(elf, self.CALLER, ranges)
        self.assertEqual(profile.return_deltas, frozenset({0, -0x10}))

    def _continuation_caller(self, selector, rs):
        return emit(
            self.CALLER,
            addiu(SP, SP, -0x10), sw(RA, SP, 0),
            regimm_link(selector, rs, self.CALLER + 8, self.CALLER + 0x18), NOP,
            jr(RA), NOP,                                   # reached only by fall-through
            addu(A0, RA, 0), lw(RA, SP, 0), jr(RA), addiu(SP, SP, 0x10),
        )

    def test_a_continuation_target_keeps_the_two_way_walk(self):
        # A conditional jump with a link into the caller's own tail: the gated walk still
        # forks into it, so the tail's release is the caller's return path.
        elf, ranges = image(self._continuation_caller(0x10, A0))   # bltzal a0
        profile = efb.profile_entry(elf, self.CALLER, ranges)
        self.assertIn(self.CALLER + 0x18, profile.depths)
        self.assertEqual(profile.return_deltas, frozenset({0, -0x10}))

    def test_an_always_taken_jump_with_a_link_has_no_fall_through(self):
        # `bal` into the same tail is always taken (#3585): the return after its slot is
        # never run, so the walk neither reaches it nor reports its unbalanced delta.
        elf, ranges = image(self._continuation_caller(0x11, 0))    # bal
        profile = efb.profile_entry(elf, self.CALLER, ranges)
        self.assertIn(self.CALLER + 0x18, profile.depths)
        self.assertNotIn(self.CALLER + 0x10, profile.depths)
        self.assertEqual(profile.return_deltas, frozenset({0}))
        self.assertEqual(efb.classify(profile), efb.CALLABLE)

    def test_the_role_is_memoized_per_image_and_range_set(self):
        elf = WordImage(self.words())
        ranges = [(self.LEAF, self.LEAKY + 12)]
        with unittest.mock.patch.object(efb, "_walk_frame", wraps=efb._walk_frame) as walk:
            for _ in range(3):
                efb.linked_target_role(elf, self.TAIL, ranges)
            efb.linked_target_role(elf, self.TAIL, list(reversed(ranges)) + [(0x1200, 0x1204)])
            self.assertEqual(walk.call_count, 1, "equal range sets share one walk")
            efb.linked_target_role(elf, self.TAIL, [(self.TAIL, self.TAIL + 8)])
            self.assertEqual(walk.call_count, 2, "a different range set is walked again")
        self.assertEqual(
            efb.linked_target_role(elf, self.TAIL, [(self.TAIL, self.TAIL + 8)]),
            efb.INDETERMINATE,
        )

    def test_bal_veneer_proves_only_a_link_relative_non_ra_jump(self):
        source, target, continuation = 0x1004, 0x1018, 0x1010
        word = regimm_link(0x11, 0, source, target)
        words = {
            source: word, source + 4: NOP, source + 8: 1,
            continuation: jr(RA), continuation + 4: NOP,
            target: addiu(8, RA, 4), target + 4: jr(8), target + 8: addu(RA, 9, 0),
        }
        ranges = [(0x1000, 0x1024)]
        proof = efb.linked_branch_continuation
        self.assertEqual(proof(WordImage(words), source, word, ranges), continuation)
        self.assertFalse(efb.linked_branch_is_call(WordImage(words), source, word, ranges))
        self.assertTrue(efb.linked_branch_is_jump(WordImage(words), source, word, ranges))
        # The target is read before the JR slot, including when that slot writes it.
        # Restore the caller's RA before the jump when its slot writes the target instead.
        changed = {**words, target + 4: addu(RA, 9, 0), target + 8: jr(8),
                   target + 12: addiu(8, 0, 0)}
        self.assertEqual(proof(WordImage(changed), source, word, [(0x1000, 0x1028)]), continuation)
        # The branch slot runs after its link write, so its RA adjustment affects the target.
        changed = {**words, source + 4: addiu(RA, RA, 4), target: addiu(8, RA, 0)}
        self.assertEqual(proof(WordImage(changed), source, word, ranges), continuation)
        # Low bits are discarded after the 32-bit addition, as at a real JR transfer.
        changed = {**words, target: addiu(8, RA, 7)}
        self.assertEqual(proof(WordImage(changed), source, word, ranges), continuation)

    def test_bal_veneer_unknown_and_ordinary_returns_remain_calls(self):
        source, target, continuation = 0x1004, 0x1018, 0x1010
        word = regimm_link(0x11, 0, source, target)
        words = {
            source: word, source + 4: NOP, source + 8: 1,
            continuation: jr(RA), continuation + 4: NOP,
            target: addiu(8, RA, 4), target + 4: jr(8), target + 8: addu(RA, 9, 0),
        }
        ranges = [(0x1000, 0x1024)]
        cases = (
            ("ordinary PC+8 return", {target: addiu(8, RA, 0)}),
            ("register return", {target: addu(8, 4, 0)}),
            ("loaded target", {target: lw(8, 4, 0)}),
            ("overwritten link in branch slot", {source + 4: addu(RA, 4, 0)}),
            ("zero destination cannot define the jump", {target: addiu(0, RA, 4)}),
            ("stack write", {target + 8: addiu(SP, SP, 4)}),
            ("control in jump slot", {target + 8: jr(RA)}),
            ("reserved JR encoding", {target + 4: jr(8) | 0x40}),
            ("unreadable jump slot", {target + 8: None}),
            ("unreadable continuation", {continuation: None}),
            ("continuation outside ranges", {target: addiu(8, RA, 0x100)}),
        )
        for name, changes in cases:
            with self.subTest(name):
                changed = {addr: value for addr, value in {**words, **changes}.items()
                           if value is not None}
                elf = WordImage(changed)
                self.assertIsNone(efb.linked_branch_continuation(elf, source, word, ranges))
                self.assertTrue(efb.linked_branch_is_call(elf, source, word, ranges))
                self.assertFalse(efb.linked_branch_is_jump(elf, source, word, ranges))
        for selector, reg in ((0x11, A0), (0x10, 0), (0x13, 0)):
            with self.subTest(selector=selector, reg=reg):
                conditional = regimm_link(selector, reg, source, target)
                elf = WordImage({**words, source: conditional})
                self.assertIsNone(efb.linked_branch_continuation(
                    elf, source, conditional, ranges))
        self.assertIsNone(efb.linked_branch_continuation(
            WordImage(words), source, word, ranges, limit=1))

    def test_bal_veneer_requires_reserved_inline_data_at_the_link(self):
        source, target, continuation = 0x1004, 0x1020, 0x1010
        word = regimm_link(0x11, 0, source, target)
        words = {
            source: word, source + 4: NOP, source + 8: 1,
            continuation: jr(RA), continuation + 4: NOP,
            target: addiu(8, RA, 4), target + 4: jr(8), target + 8: addu(RA, 9, 0),
        }
        ranges = [(0x1000, 0x102C)]
        # The fixed continuation alone does not show that an executable link is dead.
        # Even an unsupported form is inconclusive unless the reserved-word table judges it.
        for link_word in (NOP, addiu(V0, V0, 3), jr(RA), 0x0000000C,
                          0x42000018, 0x13 << 26, 0x1D << 26):
            with self.subTest(link_word=hex(link_word)):
                elf = WordImage({**words, source + 8: link_word})
                self.assertIsNone(efb.linked_branch_continuation(elf, source, word, ranges))
                self.assertTrue(efb.linked_branch_is_call(elf, source, word, ranges))
                self.assertFalse(efb.linked_branch_is_jump(elf, source, word, ranges))
        # All reserved classes can identify inline data, not just the original literal 1.
        for link_word in (1, 0x1A << 26, teqi(0, 0), (0x06 << 26) | (1 << 16)):
            with self.subTest(reserved_link_word=hex(link_word)):
                elf = WordImage({**words, source + 8: link_word})
                self.assertEqual(efb.linked_branch_continuation(
                    elf, source, word, ranges), continuation)
        missing = {pc: value for pc, value in words.items() if pc != source + 8}
        # A readable word outside the supplied executable spans supplies no data proof.
        for name, elf, allowed in (
                ("unreadable link", WordImage(missing), ranges),
                ("link outside ranges", WordImage(words),
                 [(0x1000, source + 8), (continuation, 0x102C)])):
            with self.subTest(name):
                self.assertIsNone(efb.linked_branch_continuation(elf, source, word, allowed))

    def test_bal_veneer_keeps_an_executable_link_when_ra_tracking_loses_it(self):
        source, target, callee = 0x1004, 0x1020, 0x1030
        word = regimm_link(0x11, 0, source, target)
        words = {
            source: word,
            source + 8: addu(RA, 9, 0), source + 12: jr(RA),
            source + 16: addiu(V0, V0, 3),
            target: addiu(8, RA, callee - (source + 8)), target + 4: jr(8),
        }
        cases = (
            ("zero-valued arithmetic hides the live RA",
             addiu(10, 0, 0), addu(RA, RA, 10), (jr(RA), addiu(V0, V0, 2))),
            ("the callee restores the link kept in another register",
             addu(10, RA, 0), addu(RA, 9, 0),
             (addu(RA, 10, 0), jr(RA), addiu(V0, V0, 2))),
        )
        for name, branch_slot, jump_slot, callee_words in cases:
            with self.subTest(name):
                elf, ranges = image({**words, source + 4: branch_slot, target + 8: jump_slot,
                                     **emit(callee, *callee_words)})
                self.assertIsNone(efb.linked_branch_continuation(elf, source, word, ranges))
                self.assertTrue(efb.linked_branch_is_call(elf, source, word, ranges))
                self.assertFalse(efb.linked_branch_is_jump(elf, source, word, ranges))

    def test_bal_veneer_keeps_a_return_to_the_link_after_its_jump_slot(self):
        source, target, continuation = 0x1004, 0x1020, 0x1010
        word = regimm_link(0x11, 0, source, target)
        words = {
            source: word, source + 4: addu(10, RA, 0),
            source + 8: 1, continuation: jr(RA), continuation + 4: NOP,
            target: addiu(8, RA, 4), target + 4: NOP,
            target + 8: jr(8), target + 12: NOP,
        }
        ranges = [(0x1000, 0x1030)]
        # A fixed destination can still be a callee that returns to the BAL link.
        # JR alignment makes the link's three tagged forms the same return address.
        cases = [
            (f"live link plus {offset}", {target + 12: addiu(RA, RA, offset)}, None)
            for offset in range(4)
        ]
        cases.extend((
            ("link restored in the slot",
             {target + 4: addiu(RA, RA, 4), target + 12: addu(RA, 10, 0)}, None),
            ("offset wraps back to the link",
             {target + 4: addiu(RA, RA, -1), target + 12: addiu(RA, RA, 1)}, None),
            ("link replaced in the slot", {target + 12: addu(RA, 9, 0)}, continuation),
            ("link replaced before the jump", {target + 4: addu(RA, 9, 0)}, continuation),
            ("return adjusted beyond the link", {target + 12: addiu(RA, RA, 4)}, continuation),
        ))
        for name, changes, expected in cases:
            with self.subTest(name):
                elf = WordImage({**words, **changes})
                self.assertEqual(efb.linked_branch_continuation(elf, source, word, ranges), expected)
                self.assertIs(efb.linked_branch_is_call(elf, source, word, ranges), expected is None)
                self.assertIs(efb.linked_branch_is_jump(elf, source, word, ranges), expected is not None)

    def test_bal_veneer_does_not_promote_a_return_through_ra(self):
        source, target, continuation = 0x1004, 0x1020, 0x1010
        word = regimm_link(0x11, 0, source, target)
        words = {
            source: word, source + 4: NOP, source + 8: 1,
            continuation: jr(RA), continuation + 4: NOP,
            target: addiu(RA, RA, 4), target + 4: jr(RA), target + 8: addu(RA, 9, 0),
        }
        elf, ranges = image(words)
        # A known, non-link JR destination still follows the existing RA-return contract.
        self.assertIsNone(efb.linked_branch_continuation(elf, source, word, ranges))
        self.assertTrue(efb.linked_branch_is_call(elf, source, word, ranges))
        self.assertFalse(efb.linked_branch_is_jump(elf, source, word, ranges))

    def test_bal_veneer_does_not_promote_a_readable_ordinary_link(self):
        source, target = 0x1004, 0x1020
        word = regimm_link(0x11, 0, source, target)
        words = {
            source: word, source + 4: NOP,
            source + 8: 1, source + 12: NOP,
            target: addiu(8, RA, 0), target + 4: jr(8), target + 8: addu(RA, 9, 0),
        }
        elf, ranges = image(words)
        # Readability cannot turn the ordinary PC+8 continuation into a linked jump.
        self.assertIsNone(efb.linked_branch_continuation(elf, source, word, ranges))
        self.assertTrue(efb.linked_branch_is_call(elf, source, word, ranges))
        self.assertFalse(efb.linked_branch_is_jump(elf, source, word, ranges))

    def test_bal_veneer_subtracting_a_link_value_from_zero_is_not_a_move(self):
        source, target, continuation = 0x1004, 0x1020, 0x1010
        word = regimm_link(0x11, 0, source, target)
        words = {
            source: word, source + 4: NOP, source + 8: 1,
            continuation: jr(RA), continuation + 4: NOP,
            target: addiu(8, RA, 4), target + 8: jr(10), target + 12: addu(RA, 9, 0),
        }
        ranges = [(0x1000, 0x1030)]
        subu_move = (8 << 21) | (10 << 11) | 0x23  # subu t2,t0,zero
        subu_negate = (8 << 16) | (10 << 11) | 0x23  # subu t2,zero,t0
        for instruction, expected in ((subu_move, continuation), (subu_negate, None)):
            with self.subTest(instruction=hex(instruction)):
                elf = WordImage({**words, target + 4: instruction})
                self.assertEqual(efb.linked_branch_continuation(elf, source, word, ranges), expected)
                self.assertIs(efb.linked_branch_is_call(elf, source, word, ranges), expected is None)

    def test_bal_veneer_scans_at_most_sixteen_instructions_before_the_jump_slot(self):
        source, target, continuation = 0x1004, 0x1040, 0x1010
        word = regimm_link(0x11, 0, source, target)
        for positions in (16, 17):
            words = {
                source: word, source + 4: NOP, source + 8: 1,
                continuation: jr(RA), continuation + 4: NOP,
                **emit(target, addiu(8, RA, 4), *([NOP] * (positions - 2)),
                       jr(8), addu(RA, 9, 0)),
            }
            elf, ranges = image(words)
            for limit in (15, 16, 17, efb.DEFAULT_STEP_LIMIT):
                with self.subTest(positions=positions, limit=limit):
                    expected = continuation if positions <= min(limit, 16) else None
                    self.assertEqual(efb.linked_branch_continuation(
                        elf, source, word, ranges, limit=limit), expected)
            self.assertIs(efb.linked_branch_is_call(elf, source, word, ranges), positions > 16)

    def test_bal_veneer_tracks_register_moves_and_signed_offsets(self):
        source, target, continuation = 0x1004, 0x1020, 0x1010
        word = regimm_link(0x11, 0, source, target)
        words = {
            source: word, source + 4: NOP, source + 8: 1,
            continuation: jr(RA), continuation + 4: NOP,
            target: addiu(8, RA, 8), target + 4: addu(10, 8, 0),
            target + 8: addiu(10, 10, -4), target + 12: jr(10),
            target + 16: addu(RA, 9, 0),
        }
        self.assertEqual(efb.linked_branch_continuation(
            WordImage(words), source, word, [(0x1000, 0x1034)]), continuation)

    def test_bal_veneer_requires_fixed_instruction_words_at_every_step(self):
        source, target, continuation = 0x1004, 0x1018, 0x1010
        word = regimm_link(0x11, 0, source, target)
        words = {
            source: word, source + 4: addiu(RA, RA, 0), source + 8: 1,
            continuation: jr(RA), continuation + 4: NOP,
            target: addiu(8, RA, 4), target + 4: jr(8), target + 8: addu(RA, 9, 0),
        }
        ranges = [(0x1000, 0x1024)]
        consumed = (source, source + 4, source + 8, target, target + 4, target + 8)
        for address in consumed:
            for displacement in range(-3, 4):
                with self.subTest(address=address, displacement=displacement):
                    elf = WordImage(words)
                    elf.base = 0
                    elf.relocated_words = {address + displacement: "lo16"}
                    self.assertIsNone(efb.linked_branch_continuation(elf, source, word, ranges))
                    self.assertTrue(efb.linked_branch_is_call(elf, source, word, ranges))
                    self.assertFalse(efb.linked_branch_is_jump(elf, source, word, ranges))
        # A concrete nonzero load base already supplied the words read by the proof.
        base = 0x08800000
        elf = WordImage({address + base: value for address, value in words.items()})
        elf.base = base
        elf.relocated_words = {target + base: "lo16"}
        self.assertEqual(efb.linked_branch_continuation(
            elf, source + base, word, [(lo + base, hi + base) for lo, hi in ranges]),
            continuation + base)
        # Relocations away from the consumed instructions cannot change the proof.
        elf = WordImage(words)
        elf.base = 0
        elf.relocated_words = {continuation: "word32"}
        self.assertEqual(efb.linked_branch_continuation(elf, source, word, ranges), continuation)

    def test_bal_veneer_variable_import_words_are_dynamic_at_every_base(self):
        from imports import VariableImport

        source, target, continuation = 0x1004, 0x1018, 0x1010
        word = regimm_link(0x11, 0, source, target)
        words = {
            source: word, source + 4: addiu(RA, RA, 0), source + 8: 1,
            continuation: jr(RA), continuation + 4: NOP,
            target: addiu(8, RA, 4), target + 4: jr(8), target + 8: addu(RA, 9, 0),
        }
        consumed = (source, source + 4, source + 8, target, target + 4, target + 8)
        for base in (0, 0x08800000):
            for address in consumed:
                for kind in ("lo16", "hi16", "word32"):
                    with self.subTest(base=base, address=address, kind=kind):
                        elf = WordImage({pc + base: value for pc, value in words.items()})
                        elf.base = base
                        found = (VariableImport("Synthetic", 1, ((kind, address + base),)),)
                        with unittest.mock.patch.object(elf, "sec", return_value={"addr": base}), \
                                unittest.mock.patch("imports.variable_imports", return_value=found) as parse:
                            ranges = [(0x1000 + base, 0x1024 + base)]
                            self.assertIsNone(efb.linked_branch_continuation(
                                elf, source + base, word, ranges))
                            self.assertTrue(efb.linked_branch_is_call(elf, source + base, word, ranges))
                            self.assertFalse(efb.linked_branch_is_jump(elf, source + base, word, ranges))
                            self.assertEqual(parse.call_count, 1, "parse immutable image metadata once")

    def test_bal_veneer_malformed_variable_imports_keep_the_named_boundary(self):
        from imports import ImportTableError

        source, target = 0x1004, 0x1018
        word = regimm_link(0x11, 0, source, target)
        elf = WordImage({source: word, source + 4: NOP, source + 8: 1, 0x1010: jr(RA),
                         target: addiu(8, RA, 4), target + 4: jr(8), target + 8: NOP})
        error = ImportTableError("ANALYZER_IMPORT_TABLE_INVALID", "synthetic broken reference list")
        with unittest.mock.patch.object(elf, "sec", return_value={"addr": 0}), \
                unittest.mock.patch("imports.variable_imports", side_effect=error):
            with self.assertRaises(ImportTableError) as raised:
                efb.linked_branch_continuation(elf, source, word, [(0x1000, 0x1024)])
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_TABLE_INVALID")

    def test_bal_veneer_prx_relocation_changes_the_link_offset_before_lowering(self):
        import prxload
        import scratch_dir
        from test_prx_loader_cleanroom import Module, PT_REL_A, basic_seg_with_words, reloc_a

        words = [0x03E04821, 0x04110004, NOP, 1, jr(RA), addiu(V0, 0, 7),
                 addiu(8, RA, 4), jr(8), addu(RA, 9, 0)]
        data, offsets, memsz = basic_seg_with_words(words, vaddr=0)
        module = Module(e_entry=offsets[0])
        module.add_seg(0, data, memsz, flags=5)
        module.add_reloc(PT_REL_A, reloc_a(offsets[6], 6))
        blob = module.build()
        source, target, continuation = offsets[1], offsets[6], offsets[4]
        ranges = [(offsets[0], offsets[-1] + 4)]
        link_image = analyze.Elf(blob, base=0)
        self.assertEqual(link_image.relocated_words, {target: "lo16"})
        self.assertEqual(efb.read32(link_image, target), addiu(8, RA, 4))
        loaded = analyze.Elf(blob, base=0x40)
        loaded_word = efb.read32(loaded, target + 0x40)
        self.assertEqual(loaded_word, addiu(8, RA, 0x44))
        self.assertNotEqual((source + 0x40 + 8 + 0x44) & ~3, continuation + 0x40)
        self.assertIsNone(efb.linked_branch_continuation(
            link_image, source, words[1], ranges))
        # A concrete base whose low half is zero still has the original fixed +4.
        fixed = analyze.Elf(blob, base=0x10000)
        self.assertEqual(efb.linked_branch_continuation(
            fixed, source + 0x10000, words[1], [(lo + 0x10000, hi + 0x10000) for lo, hi in ranges]),
            continuation + 0x10000)
        # ProgramImage deliberately retains unapplied relocation metadata. Its CFG
        # cannot promote the pre-relocation bytes to a fixed continuation either.
        with scratch_dir.TemporaryDirectory(prefix="bal_reloc_") as tmp:
            path = Path(tmp) / "synthetic.prx"
            path.write_bytes(blob)
            image = prxload.load_program_image(path)
        self.assertTrue(image.relocations)
        self.assertIsNone(efb.linked_branch_continuation(image, source, words[1], ranges))
        report = analyze.canonical_cfg_report(image, ranges, [offsets[0]])
        self.assertTrue(any(edge["source"] == source and edge["kind"] == "call"
                            for edge in report["edges"]))

    def test_bal_veneer_reads_real_variable_import_metadata_before_lowering(self):
        import imports
        import prxload
        import scratch_dir
        from test_prx_loader_cleanroom import Module, basic_seg_with_words, import_record

        words = [0x03E04821, 0x04110004, NOP, 1, jr(RA), addiu(V0, 0, 7),
                 addiu(8, RA, 4), jr(8), addu(RA, 9, 0)]
        raw, offsets, _memsz = basic_seg_with_words(words, vaddr=0)
        data = bytearray(raw)
        table = len(data)
        name, pairs, refs = table + 24, table + 36, table + 44
        struct.pack_into("<II", data, 44, table, table + 24)
        data.extend(import_record(name, 1, 0, 0, 0, vartable=pairs))
        data.extend(b"Synthetic\0\0\0")
        data.extend(struct.pack("<II", refs, 0x1234))
        data.extend(struct.pack("<II", (6 << 26) | (offsets[6] >> 2), 0))
        source, target = offsets[1], offsets[6]
        ranges = [(offsets[0], offsets[-1] + 4)]
        for named in (False, True):
            with self.subTest(named_module_info=named):
                module = Module(e_entry=offsets[0])
                module.add_seg(0, data, flags=5)
                if named:
                    module.add_section(".rodata.sceModuleInfo", 1, 0, data[:52], flags=2)
                blob = module.build()
                for base in (0, 0x08800000):
                    elf = analyze.Elf(blob, base=base)
                    self.assertEqual(imports.variable_imports(elf)[0].references,
                                     (("lo16", target + base),))
                    self.assertIsNone(efb.linked_branch_continuation(
                        elf, source + base, words[1], [(lo + base, hi + base) for lo, hi in ranges]))
                with scratch_dir.TemporaryDirectory(prefix="bal_import_") as tmp:
                    path = Path(tmp) / "synthetic.prx"
                    path.write_bytes(blob)
                    image = prxload.load_program_image(path)
                # ProgramImage has no variable sites. Its empty import list in a
                # stripped image is also inconclusive: it did not parse module info.
                self.assertEqual(bool(image.imports), named)
                self.assertIsNone(efb.linked_branch_continuation(image, source, words[1], ranges))

    def test_bal_veneer_raw_program_image_keeps_the_call_contract(self):
        import prxload
        import scratch_dir
        from test_prx_loader_cleanroom import Module, basic_seg_with_words

        words = [0x03E04821, 0x04110004, NOP, 1, jr(RA), addiu(V0, 0, 7),
                 addiu(8, RA, 4), jr(8), addu(RA, 9, 0)]
        data, offsets, memsz = basic_seg_with_words(words, vaddr=0)
        module = Module(e_entry=offsets[0])
        module.add_seg(0, data, memsz, flags=5)
        module.add_section(".rodata.sceModuleInfo", 1, 0, data[:52], flags=2)
        with scratch_dir.TemporaryDirectory(prefix="bal_static_") as tmp:
            path = Path(tmp) / "synthetic.prx"
            path.write_bytes(module.build())
            image = prxload.load_program_image(path)
        self.assertIsNotNone(image.module)
        self.assertFalse(image.relocations or image.imports)
        # The reader's empty lists do not establish complete loader patch metadata.
        # Keep the new proof on Elf's authoritative interpretation of the same bytes.
        ranges = [(offsets[0], offsets[-1] + 4)]
        self.assertIsNone(efb.linked_branch_continuation(image, offsets[1], words[1], ranges))
        self.assertEqual(efb.linked_branch_continuation(
            analyze.Elf(module.build(), base=0), offsets[1], words[1], ranges), offsets[4])


if __name__ == "__main__":
    unittest.main()
