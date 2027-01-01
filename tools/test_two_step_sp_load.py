# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""A move of a loaded word into $sp is a load of $sp in two steps (#3700).

A stack-swapping switch reads the other stack's pointer into a register and moves it into $sp
(`lw a1, 0(t9); move sp, a1`). Generated code (_frame_step in tools/codegen.py) and the
interpreter (loads_sp and note_loaded_words in src/rt/guest_interp.c) both count such a move as
a load of $sp: if it leaves the body's frame, the body owes no restore of its entry $sp. Each
part of the rule has a fixture here that a mutant of that part fails: the move in a delay slot
or outside one, a copy of the loaded word, and a loaded word later overwritten by another
value, which is no longer a loaded one.

StackShapeTests has every way back to a frame a body left (#5961, #5992), and a body that leaves
for code it also holds (#5991), in one image. It runs translated, in the interpreter and in mixes.

The fixtures run through the depth probe of tools/test_dispatch_call_boundary.py: generated,
compiled and run natively, and with one body left to the interpreter (`--omit-aot`). A mutant
is applied to a scratch copy of its source, never to the checkout.

RareShapeTests runs rare shapes of code translated and in the interpreter, and compares every
register at the end (#5961), or the name both stop by.
"""

from __future__ import annotations

import itertools
import os
import shutil
import unittest
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import NamedTuple

try:
    from tools import codegen, scratch_dir
    from tools import test_dispatch_call_boundary as boundary
except ModuleNotFoundError:
    import codegen  # type: ignore[no-redef]
    import scratch_dir  # type: ignore[no-redef]
    import test_dispatch_call_boundary as boundary  # type: ignore[no-redef]


ROOT = Path(__file__).resolve().parent.parent
CC = shutil.which("gcc")
#: The sources a mutant here changes (a scratch copy of), by the name the probe takes.
MUTATED_SOURCES = {
    "codegen.py": ROOT / "tools" / "codegen.py",
    "guest_interp.c": ROOT / "src" / "rt" / "guest_interp.c",
}

_A1, _A2, _S0, _S1, _S2, _S3, _T8, _T9, _SP, _V0, _RA = 5, 6, 16, 17, 18, 19, 24, 25, 29, 2, 31
_A0, _T0, _T1, _FP = 4, 8, 9, 30
_NOP = 0
_PROBE_SP = boundary._PROBE_SP
_SWITCHED = _PROBE_SP - 0x60   # the other stack's $sp each switch below loads
_F = "--omit-aot=0x00001010"   # F, the body that loads $sp, left to the interpreter

Run = tuple[int, str, dict[str, int]]


def _with_t(body: list[int]) -> tuple[tuple[int, ...], int]:
    """``body`` (F, from 0x1010) followed by T, an entry of its own that returns to F's caller
    with v0 = 0x5A; the words and T's address."""
    t = boundary._PROBE_BASE + 4 * (4 + len(body))
    words = boundary._probe_program([
        *body,
        boundary._addiu(_V0, 0, 0x5A), boundary._jr(_RA), _NOP,    # T
        boundary._jal(t), _NOP,                                    # T is an entry
    ])
    assert len(words) == (t + 0x14 - boundary._PROBE_BASE) // 4, "the fixture's labels moved"
    return words, t


def _switch_through_a_register(*, in_the_slot: bool = True,
                               through_a_copy: bool = False) -> tuple[tuple[int, ...], int]:
    """F loads the other stack's pointer into t9 and moves it into $sp, below where it was,
    then hands on to T by `j`: a $sp load in two steps.

    The slot F reads is at an offset the frame walk does not know (F addresses it through a
    copy of $sp), so the word is a loaded one. ``through_a_copy`` moves it through a2 first
    (`move a2, t9; move sp, a2`); ``in_the_slot`` puts the move into $sp in the delay slot of
    the `j`, or else before it. As for a `lw sp`, the move leaves F's frame downwards and F owes
    no restore: T returns to F's caller on the stack F switched to, v0 = 0x5A,
    v1 = _PROBE_SP - 0x60.
    """
    held = _A2 if through_a_copy else _T9
    body = [
        boundary._addiu(_SP, _SP, -0x20), boundary._addiu(_T8, _SP, -0x40),    # 0x1010 F
        boundary._ori(_A1, _SP, 0), boundary._sw(_T8, 0x10, _A1),    # the slot, through a copy
        boundary._lw(_T9, 0x10, _A1),                                # load the other $sp
    ]
    if through_a_copy:
        body.append(boundary._addu(_A2, _T9, 0))                     # move a2, t9
    t = boundary._PROBE_BASE + 4 * (4 + len(body) + (2 if in_the_slot else 3))
    move = boundary._addu(_SP, held, 0)                              # move sp, held
    body += [boundary._j(t), move] if in_the_slot else [move, boundary._j(t), _NOP]
    words, at = _with_t(body)
    assert at == t, "the fixture's labels moved"
    return words, t


def _an_alloca_through_a_register_that_held_a_loaded_word() -> tuple[int, ...]:
    """F loads a word into a1, then overwrites a1 with a lowered copy of $sp and moves that
    into $sp: an alloca, not a switch, though a1 once held a loaded word. F owes its entry $sp,
    so after T returns, F's caller is back at _PROBE_SP: v0 = 0x5A, v1 = _PROBE_SP.
    """
    t = 0x102C
    words, at = _with_t([
        boundary._addiu(_SP, _SP, -0x20), boundary._sw(_RA, 0x1C, _SP),        # 0x1010 F
        boundary._lw(_A1, 0x1C, _SP),           # a1 holds a loaded word
        boundary._addiu(_A1, _SP, -0x40),       # ... and then another value: $sp - 0x40
        boundary._addu(_SP, _A1, 0),            # move sp, a1: the alloca
        boundary._j(t), _NOP,
    ])
    assert at == t, "the fixture's labels moved"
    return words


def _an_alloca_whose_arithmetic_equals_the_loaded_word() -> tuple[int, ...]:
    """The fixture above with one change: the word F loads into a1 is exactly the value its
    alloca arithmetic computes next (review of #3700 at c26ef2850). The `addiu` still writes a1,
    so a1 holds no loaded word and the move into $sp is an alloca: v1 = _PROBE_SP in every tier.
    """
    t = 0x1034
    words, at = _with_t([
        boundary._addiu(_SP, _SP, -0x20), boundary._sw(_RA, 0x1C, _SP),        # 0x1010 F
        boundary._addiu(_T8, _SP, -0x40), boundary._sw(_T8, 0x18, _SP),
        boundary._lw(_A1, 0x18, _SP),           # a1 = $sp - 0x40, loaded
        boundary._addiu(_A1, _SP, -0x40),       # the same value, now computed
        boundary._addu(_SP, _A1, 0),            # move sp, a1: the alloca
        boundary._j(t), _NOP,
    ])
    assert at == t, "the fixture's labels moved"
    return words


def _a_loaded_word_held_across_a_call(held: int) -> tuple[int, ...]:
    """F loads the other stack's pointer into ``held`` (through a copy of $sp, so the walk knows
    no offset for it), calls G, which writes nothing, reloads $ra and moves ``held`` into $sp
    before `j T`. A callee-saved register (s0) still holds the loaded word after the call: a
    switch, v1 = _SWITCHED. A register a callee may change (t9) holds no loaded word after it,
    whatever G did: an alloca-like move F owes its entry $sp for, v1 = _PROBE_SP.
    """
    t, g = 0x1048, 0x1040
    words, at = _with_t([
        boundary._addiu(_SP, _SP, -0x20), boundary._sw(_RA, 0x1C, _SP),        # 0x1010 F
        boundary._addiu(_T8, _SP, -0x40), boundary._ori(_A1, _SP, 0),
        boundary._sw(_T8, 0x10, _A1), boundary._lw(held, 0x10, _A1),          # the loaded word
        boundary._jal(g), _NOP,
        boundary._lw(_RA, 0x1C, _SP), boundary._addu(_SP, held, 0),           # move sp, held
        boundary._j(t), _NOP,
        boundary._jr(_RA), _NOP,                                              # 0x1040 G
    ])
    assert at == t, "the fixture's labels moved"
    return words


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the generated depth probe")
class TwoStepSpLoadTests(unittest.TestCase):
    """Each fixture in each tier, then the mutant of the part of the rule it pins."""

    def _run(self, words: tuple[int, ...], codegen_args: tuple[str, ...] = (),
             mutate: dict[str, tuple[str, str]] | None = None) -> Run:
        unknown = set(mutate or {}) - set(MUTATED_SOURCES)
        if unknown:
            raise AssertionError(f"unsupported mutation target(s): {sorted(unknown)}")
        with scratch_dir.TemporaryDirectory(prefix="two_step_sp_") as tmp:
            exe, output = boundary._build_depth_probe(
                words, Path(tmp), codegen_args=codegen_args, mutate=mutate)
            what = "MUTANT_BUILD_FAILED (not a semantic kill)" if mutate else "BUILD_FAILED"
            if exe is None:
                self.fail(f"{what}\n{output}")
            result: Run = boundary._run_depth_probe(exe, 0)
        return result

    def _assert_tiers(self, words: tuple[int, ...], tiers: tuple[tuple[str, ...], ...],
                      v1: int) -> None:
        for codegen_args in tiers:
            with self.subTest(omitted=codegen_args):
                rc, output, fields = self._run(words, codegen_args)
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x5A, output)
                self.assertEqual(fields.get("v1"), v1, output)

    def _assert_mutant_fails(self, name: str, words: tuple[int, ...],
                             mutate: dict[str, tuple[str, str]], wrong_v1: int,
                             codegen_args: tuple[str, ...] = ()) -> None:
        """The mutant is killed only for its semantic: the probe finishes (rc 0), T still ran
        (v0 = 0x5A), and F's caller is left at ``wrong_v1``, the $sp the mutated rule gives.
        Any other ending is WRONG_REASON, never a kill."""
        rc, output, fields = self._run(words, codegen_args, mutate)
        if rc != 0 or fields.get("v0") != 0x5A:
            self.fail(f"{name}: WRONG_REASON (rc={rc}, v0={fields.get('v0')})\n{output}")
        self.assertEqual(fields.get("v1"), wrong_v1, f"{name}: MUTANT_SURVIVED\n{output}")
        print(f"{name}: MUTANT_EXECUTED_AND_SEMANTIC_TEST_FAILED")

    def test_a_switch_through_a_register_keeps_the_stack_it_loaded(self) -> None:
        # F moves a loaded word into $sp (`lw t9; move sp, t9`) in the `j`'s delay slot.
        # Before #3700 the frame walk and the interpreter's check (sp_load_leaves_frame) counted
        # only `lw sp` as a load, so F owed its entry $sp and its record, or its interpreted
        # run, raised $sp back above the switch: v1 = _PROBE_SP. Native, F interpreted and T
        # interpreted agree.
        words, t = _switch_through_a_register()
        self._assert_tiers(words, ((), (_F,), (f"--omit-aot=0x{t:08x}",)), _SWITCHED)
        # K3: the walk counts only `lw sp` as a load of $sp.
        self._assert_mutant_fails(
            "K3-a-move-of-a-loaded-word-is-not-a-sp-load", words,
            {"codegen.py": ("(w >> 26 == 0x23 and rt(w) == 29 or _moves_into_sp(w))",
                            "(w >> 26 == 0x23 and rt(w) == 29)")},
            _PROBE_SP)
        # K4: the interpreter counts only `lw sp` as a load of $sp.
        self._assert_mutant_fails(
            "K4-an-interpreted-move-of-a-loaded-word-is-not-a-sp-load", words,
            {"guest_interp.c": (
                "    return dest == 29u && source != 0u && source != 29u && "
                "(words->mask >> source & 1u) != 0u;",
                "    (void)dest; (void)source; return 0;")},
            _PROBE_SP, codegen_args=(_F,))

    def test_a_switch_through_a_register_outside_a_delay_slot_keeps_the_stack_it_loaded(
            self) -> None:
        # The same switch with `move sp, t9` before the `j`: the interpreter decides it as a
        # step of its own, not as a delay slot.
        words, _t = _switch_through_a_register(in_the_slot=False)
        self._assert_tiers(words, ((), (_F,)), _SWITCHED)
        # I3: an interpreted move outside a delay slot is not a load (`lw sp` still is): F's
        # run owes its entry $sp and raises the switched $sp back to it.
        self._assert_mutant_fails(
            "I3-an-interpreted-move-outside-a-delay-slot-is-not-a-sp-load", words,
            {"guest_interp.c": (
                "const int step_loads_sp = loads_sp(opcode, &loaded_words);",
                "const int step_loads_sp = (opcode >> 26) == 0x23u && "
                "((opcode >> 16) & 31u) == 29u;")},
            _PROBE_SP, codegen_args=(_F,))

    def test_a_switch_through_a_copy_of_a_loaded_word_keeps_the_stack_it_loaded(self) -> None:
        # `lw t9; move a2, t9; move sp, a2`: a copy of a loaded word is a loaded word too.
        words, _t = _switch_through_a_register(through_a_copy=True)
        self._assert_tiers(words, ((), (_F,)), _SWITCHED)
        # M8: generated code's walk marks only the target of a `lw` as loaded, never a copy.
        self._assert_mutant_fails(
            "M8-a-copy-of-a-loaded-word-is-not-loaded", words,
            {"codegen.py": ("    if loaded and target != 29:\n",
                            "    if loaded and target != 29 and op == 0x23:\n")},
            _PROBE_SP)
        # I1: the interpreter marks only the target of a `lw` as loaded, never a copy.
        self._assert_mutant_fails(
            "I1-an-interpreted-copy-of-a-loaded-word-is-not-loaded", words,
            {"guest_interp.c": ("} else if (source == 0u || !source_was_loaded) {",
                                "} else if (1 || source == 0u || !source_was_loaded) {")},
            _PROBE_SP, codegen_args=(_F,))

    def test_a_register_overwritten_after_a_load_holds_no_loaded_word(self) -> None:
        # a1 held a loaded word, then F's own lowered $sp: moving it into $sp is an alloca,
        # so F owes its entry $sp, native and interpreted.
        words = _an_alloca_through_a_register_that_held_a_loaded_word()
        self._assert_tiers(words, ((), (_F,)), _PROBE_SP)
        # I2: the interpreter keeps a register's loaded mark after another value replaces the
        # word: the alloca reads as a switch and F's caller is left 0x60 too low.
        self._assert_mutant_fails(
            "I2-a-loaded-mark-survives-an-overwrite", words,
            {"guest_interp.c": (
                "((written >> r & 1u) != 0u || s->r[r] != words->value[r]))",
                "0)")},
            _PROBE_SP - 0x60, codegen_args=(_F,))

    def test_a_register_overwritten_with_the_word_it_loaded_holds_no_loaded_word(self) -> None:
        # The write decides, not the value: an `addiu` that computes the very word the load gave
        # still makes a1 an alloca's register, native and interpreted (review of #3700 at
        # c26ef2850: before, the interpreter kept the mark and left F's caller 0x60 low).
        words = _an_alloca_whose_arithmetic_equals_the_loaded_word()
        self._assert_tiers(words, ((), (_F,)), _PROBE_SP)
        # I5: the interpreter drops a mark only when the register's value changes.
        self._assert_mutant_fails(
            "I5-an-interpreted-equal-value-write-keeps-the-loaded-mark", words,
            {"guest_interp.c": ("((written >> r & 1u) != 0u || s->r[r] != words->value[r]))",
                                "(s->r[r] != words->value[r]))")},
            _PROBE_SP - 0x60, codegen_args=(_F,))

    def test_a_callee_saved_register_keeps_its_loaded_word_across_a_call(self) -> None:
        # `lw s0; jal G; move sp, s0`: a callee preserves s0, so the move is still a switch.
        words = _a_loaded_word_held_across_a_call(_S0)
        self._assert_tiers(words, ((), (_F,)), _SWITCHED)
        # X3: a call in generated code drops the loaded marks of callee-saved registers too.
        self._assert_mutant_fails(
            "X3-a-call-drops-callee-saved-loaded-marks", words,
            {"codegen.py": ("                    or k - _LOADED in _CALL_SAVED_GPRS}",
                            "                    }")},
            _PROBE_SP)

    def test_a_caller_saved_register_holds_no_loaded_word_after_a_call(self) -> None:
        # `lw t9; jal G; move sp, t9`: a callee may change t9, so after the call it holds no
        # loaded word in either tier, even though this G leaves it as it was.
        words = _a_loaded_word_held_across_a_call(_T9)
        self._assert_tiers(words, ((), (_F,)), _PROBE_SP)
        # I6: the interpreter keeps every loaded mark across a native call.
        self._assert_mutant_fails(
            "I6-an-interpreted-call-keeps-caller-saved-loaded-marks", words,
            {"guest_interp.c": ("                loaded_words.mask &= ~SR_LOADED_CALL_CLOBBERED;\n",
                                "")},
            _SWITCHED, codegen_args=(_F,))

    def test_a_link_write_replaces_the_loaded_word_before_its_delay_slot(self) -> None:
        # F saves its caller's link in a2. The PC-reading JAL overwrites the loaded
        # $ra before the move in its slot, so the slot does not load a foreign stack.
        link, tail = 0x1028, 0x1034
        words, at = _with_t([
            boundary._addiu(_SP, _SP, -0x20), boundary._addu(_A2, _RA, 0),
            boundary._sw(_RA, 0x1C, _SP), boundary._lw(_RA, 0x1C, _SP),
            boundary._jal(link), boundary._addu(_SP, _RA, 0),
            boundary._addu(_RA, _A2, 0), boundary._j(tail), _NOP,
        ])
        self.assertEqual(at, tail)
        self._assert_tiers(words, ((), (_F,)), _PROBE_SP)
        self._assert_mutant_fails(
            "M9-a-link-in-generated-code-preserves-the-loaded-mark", words,
            {"codegen.py": ("if link_reg and _LOADED + link_reg in regs:",
                            "if False and link_reg and _LOADED + link_reg in regs:")},
            link)
        self._assert_mutant_fails(
            "I4-an-interpreted-link-preserves-the-loaded-mark", words,
            {"guest_interp.c": ("loaded_words.mask &= ~(1u << link_reg);",
                               "(void)link_reg;")},
            link, codegen_args=(_F,))


def _there_and_back(back: str) -> tuple[tuple[int, ...], tuple[int, int]]:
    """F runs G on another stack, comes back to its own and leaves through a jump table to P,
    its epilogue; the words, and the entries G and P.

    F keeps its $sp in s0 (``back`` = "move") or in memory ("load"), and addresses that memory
    through a copy of $sp the frame walk does not know. P frees F's frame and returns:
    v0 = 0x5A, v1 = _PROBE_SP.
    """
    g, p = 0x1050, 0x1058
    keep = boundary._sw(_SP, 0x14, _S1) if back == "load" else boundary._addu(_S0, _SP, 0)
    come_back = boundary._lw(_SP, 0x14, _S1) if back == "load" else boundary._addu(_SP, _S0, 0)
    words = boundary._probe_program([
        boundary._addiu(_SP, _SP, -0x20), boundary._sw(_RA, 0x1C, _SP),        # 0x1010 F
        boundary._addiu(_T8, _SP, -0x200), boundary._ori(_S1, _SP, 0),
        boundary._sw(_T8, 0x10, _S1), keep,
        boundary._lw(_SP, 0x10, _S1),                                          # the other stack
        boundary._jal(g), _NOP,
        come_back,
        boundary._ori(_T9, 0, p), boundary._sw(_T9, 0x18, _S1),                # the table
        boundary._lw(_T9, 0x18, _S1), _NOP,
        boundary._jr(_T9), _NOP,
        boundary._jr(_RA), boundary._addiu(_V0, 0, 0x20),                      # 0x1050 G
        boundary._lw(_RA, 0x1C, _SP), boundary._addiu(_V0, _V0, 0x3A),         # 0x1058 P
        boundary._jr(_RA), boundary._addiu(_SP, _SP, 0x20),
        boundary._jal(g), _NOP, boundary._jal(p), _NOP,                        # both are entries
    ])
    assert len(words) == (p + 0x20 - boundary._PROBE_BASE) // 4, "the fixture's labels moved"
    return words, (g, p)


def _leaves_again(shape: str, back: str = "move") -> tuple[tuple[int, ...], tuple[int, int], int]:
    """F goes to another stack, saves that stack's $sp in s2, comes back to its own and goes
    there again by s2; the words, the entries G and P, and the $sp P is reached with.

    ``shape`` is "move" (`move s2, sp`), "addiu" (`addiu s2, sp, -0x10`), "slot" (the copy and
    the second leave in delay slots), "again" (a copy of the copy), "known" (F lowers $sp to an
    address the walk knows before the copy) or "j" (F reaches P by `j`, not by a computed jump).
    P is a leaf that writes no $sp: v0 = 0x5A, v1 = that $sp.
    """
    g, p = 0x1060, 0x1068
    offset = -0x10 if shape == "addiu" else 0
    first = _S3 if shape == "again" else _S2
    copy = boundary._addiu(first, _SP, offset) if offset else boundary._addu(first, _SP, 0)
    keep = boundary._sw(_SP, 0x14, _S1) if back == "load" else boundary._addu(_S0, _SP, 0)
    come_back = boundary._lw(_SP, 0x14, _S1) if back == "load" else boundary._addu(_SP, _S0, 0)
    leave = boundary._addu(_SP, _S2, 0)
    slot = shape == "slot"
    words = boundary._probe_program([
        boundary._addiu(_SP, _SP, -0x20), boundary._sw(_RA, 0x1C, _SP),        # 0x1010 F
        boundary._addiu(_T8, _SP, -0x200), boundary._ori(_S1, _SP, 0),
        boundary._sw(_T8, 0x10, _S1), keep, boundary._addiu(_S3, _SP, -0x300),
        boundary._lw(_SP, 0x10, _S1),                                          # the other stack
        boundary._addu(_SP, _S3, 0) if shape == "known" else _NOP,
        _NOP if slot else copy,
        boundary._jal(g), copy if slot else _NOP,
        boundary._addu(_S2, _S3, 0) if shape == "again" else _NOP,
        come_back,
        boundary._jal(g), _NOP,
        boundary._ori(_T9, 0, p), _NOP if slot else leave,                     # there again
        boundary._j(p) if shape == "j" else boundary._jr(_T9), leave if slot else _NOP,
        boundary._jr(_RA), _NOP,                                               # 0x1060 G
        boundary._lw(_RA, 0x1C, _S1), boundary._addiu(_V0, 0, 0x5A),           # 0x1068 P
        boundary._jr(_RA), _NOP,
        boundary._jal(g), _NOP, boundary._jal(p), _NOP,                        # both are entries
    ])
    assert len(words) == (p + 0x20 - boundary._PROBE_BASE) // 4, "the fixture's labels moved"
    return words, (g, p), _PROBE_SP - (0x320 if shape == "known" else 0x220) + offset


def _a_copy_one_way_takes_on_another_stack() -> tuple[tuple[int, ...], tuple[int, int]]:
    """F lowers $sp to a copy of it, less 0x10, that it took on another stack with a0 = 0 and on
    its own with another a0; the words, and the entries T and U.

    With a0 = 0 the move leaves F's frame: T returns there, v0 = 0x5A, v1 = _PROBE_SP - 0x230.
    With another a0 it is an alloca: U frees F's frame, v0 = 0x5B, v1 = _PROBE_SP.
    """
    t, u = 0x1058, 0x1064
    words = boundary._probe_program([
        boundary._addiu(_SP, _SP, -0x20), boundary._sw(_RA, 0x1C, _SP),        # 0x1010 F
        boundary._addiu(_T8, _SP, -0x200), boundary._ori(_S1, _SP, 0),
        boundary._sw(_T8, 0x10, _S1), boundary._addu(_S0, _SP, 0),
        boundary._i(0x05, 4, 0, (0x1034 - 0x102C) >> 2), _NOP,                 # bne a0, $zero
        boundary._lw(_SP, 0x10, _S1),                                          # the other stack
        boundary._addiu(_S2, _SP, -0x10),                                      # 0x1034 both ways
        boundary._addu(_SP, _S0, 0), boundary._addu(_SP, _S2, 0),
        boundary._i(0x05, 4, 0, (0x1050 - 0x1044) >> 2),
        boundary._lw(_RA, 0x1C, _S1),
        boundary._j(t), _NOP,
        boundary._j(u), _NOP,                                                  # 0x1050
        boundary._addiu(_V0, 0, 0x5A), boundary._jr(_RA), _NOP,                # 0x1058 T
        boundary._addiu(_V0, 0, 0x5B), boundary._jr(_RA),                      # 0x1064 U
        boundary._addiu(_SP, _SP, 0x30),
        boundary._jal(t), _NOP, boundary._jal(u), _NOP,
    ])
    assert len(words) == (u + 0x1C - boundary._PROBE_BASE) // 4, "the fixture's labels moved"
    return words, (t, u)


def _through_other_stacks(*offsets: int) -> tuple[tuple[int, ...], tuple[int]]:
    """F leaves its frame, 0x20 deep, for each stack of ``offsets`` in turn (from the $sp it was
    entered at) by `lw sp` and hands on to P on the last one; the words, and the entry P. P
    writes no $sp: v0 = 0x5A, v1 = the last stack."""
    p = 0x1020 + 0xC * len(offsets) + 0xC
    words = boundary._probe_program([
        boundary._addiu(_SP, _SP, -0x20), boundary._sw(_RA, 0x1C, _SP),        # 0x1010 F
        boundary._ori(_S1, _SP, 0), _NOP,
        *(word for at, offset in enumerate(offsets) for word in (
            boundary._addiu(_T8, _S1, offset + 0x20), boundary._sw(_T8, 4 * at, _S1),
            boundary._lw(_SP, 4 * at, _S1))),
        boundary._ori(_T9, 0, p), boundary._jr(_T9), _NOP,
        boundary._lw(_RA, 0x1C, _S1), boundary._addiu(_V0, 0, 0x5A),           # P
        boundary._jr(_RA), _NOP,
        boundary._jal(p), _NOP,
    ])
    assert len(words) == (p + 0x18 - boundary._PROBE_BASE) // 4, "the fixture's labels moved"
    return words, (p,)


def _one_way_loses_the_loaded_word(by: str) -> tuple[tuple[int, ...], tuple[int, int, int]]:
    """F loads the other stack's pointer into a register on both ways and moves it into $sp once
    they joined, but with a0 not 0 the register holds no loaded word any more: a call that may
    change t9 (``by`` = "call"), or the link of a `jal` to the next word written over $ra
    ("link"), came between. The words, and the entries T, U and G.

    With a0 = 0 T returns on the other stack, v0 = 0x5A, v1 = _SWITCHED. With another a0 F owes
    its entry $sp: U sets it back by s0, v0 = 0x5B, v1 = _PROBE_SP.
    """
    held = _RA if by == "link" else _T9
    t, u, g = 0x1068, 0x1074, 0x1080
    words = boundary._probe_program([
        boundary._addu(_S0, _SP, 0), boundary._addiu(_SP, _SP, -0x20),         # 0x1010 F
        boundary._addiu(_T8, _SP, -0x40), boundary._ori(_S1, _SP, 0),
        boundary._sw(_T8, 0x10, _S1), boundary._sw(_RA, 0x1C, _S1),
        boundary._beq(4, 0, 0x1028, 0x1044), _NOP,
        boundary._lw(held, 0x10, _S1),                                         # 0x1030 one way
        boundary._jal(0x103C if by == "link" else g), _NOP,
        boundary._beq(0, 0, 0x103C, 0x1048), _NOP,
        boundary._lw(held, 0x10, _S1),                                         # 0x1044 the other
        boundary._addu(_SP, held, 0),                                          # 0x1048 both
        boundary._lw(_RA, 0x1C, _S1),
        boundary._i(0x05, 4, 0, (0x1060 - 0x1054) >> 2), _NOP,                 # 0x1050
        boundary._j(t), _NOP, boundary._j(u), _NOP,                            # 0x1058, 0x1060
        boundary._addiu(_V0, 0, 0x5A), boundary._jr(_RA), _NOP,                # 0x1068 T
        boundary._addiu(_V0, 0, 0x5B), boundary._jr(_RA),                      # 0x1074 U
        boundary._addu(_SP, _S0, 0),
        boundary._jr(_RA), _NOP,                                               # 0x1080 G
        boundary._jal(t), _NOP, boundary._jal(u), _NOP, boundary._jal(g), _NOP,
    ])
    assert len(words) == (g + 0x20 - boundary._PROBE_BASE) // 4, "the fixture's labels moved"
    return words, (t, u, g)


def _one_way_loads(shape: str) -> tuple[tuple[int, ...], tuple[int, int, int]]:
    """F moves a1 into $sp after two ways joined; the words, and the entries T, U and G.

    With a0 = 0 a1 is the other stack's pointer, loaded from memory: a switch, and F hands on to
    T, a leaf that returns there, v0 = 0x5A, v1 = _SWITCHED. With another a0 a1 is F's own
    lowered $sp, an alloca: F hands its live frame to U, which frees it, v0 = 0x5B,
    v1 = _PROBE_SP. ``shape`` is "plain", "later" (the loading way is the branch's target, so
    the walk meets the two in the other order), "slots" (the load and the move in delay slots),
    "copy" (through a2) or "call" (through s0, across a call of G).
    """
    held = {"copy": _A2, "call": _S0}.get(shape, _A1)
    load = boundary._lw(held if shape != "copy" else _A1, 0x10, _T9)
    alloca = boundary._addiu(held if shape != "copy" else _A1, _SP, -0x40)
    other, join = 0x1034, 0x103C
    ways = (alloca, load) if shape == "later" else (load, alloca)
    choose = 0x04 if shape == "later" else 0x05    # beq or bne a0, $zero
    leave, t, u, g = 0x1054, 0x1064, 0x1070, 0x107C
    between = {"copy": [boundary._addu(_A2, _A1, 0), _NOP],
               "call": [boundary._jal(g), _NOP]}.get(shape, [_NOP, _NOP])
    move = boundary._addu(_SP, held, 0)
    words = boundary._probe_program([
        boundary._addiu(_SP, _SP, -0x20), boundary._addiu(_T8, _SP, -0x40),    # 0x1010 F
        boundary._ori(_T9, _SP, 0), boundary._sw(_T8, 0x10, _T9),
        boundary._i(choose, 4, 0, (other - 0x1024) >> 2), boundary._sw(_RA, 0x1C, _SP),
        *([_NOP, boundary._j(join), load] if shape == "slots"                  # 0x1028 one way
          else [ways[0], boundary._j(join), _NOP]),
        ways[1], _NOP,                                                         # 0x1034 the other
        *between,                                                              # 0x103C both
        *([boundary._beq(0, 0, 0x1044, 0x104C), move] if shape == "slots" else [move, _NOP]),
        boundary._i(0x05, 4, 0, (0x105C - 0x1050) >> 2), _NOP,                 # 0x104C
        boundary._j(t), boundary._lw(_RA, 0x1C, _T9),                          # 0x1054
        boundary._j(u), boundary._lw(_RA, 0x1C, _T9),                          # 0x105C
        boundary._addiu(_V0, 0, 0x5A), boundary._jr(_RA), _NOP,                # 0x1064 T
        boundary._addiu(_V0, 0, 0x5B), boundary._jr(_RA),                      # 0x1070 U
        boundary._addiu(_SP, _SP, 0x60),
        boundary._jr(_RA), _NOP,                                               # 0x107C G
        boundary._jal(t), _NOP, boundary._jal(u), _NOP, boundary._jal(g), _NOP,
    ])
    assert len(words) == (g + 0x20 - boundary._PROBE_BASE) // 4 and leave == 0x1054, \
        "the fixture's labels moved"
    return words, (t, u, g)


def _branch_out_of_the_named_code(branch: int, taken_from: int) -> tuple[tuple[int, ...], int, int]:
    """F branches to X, executable words after the .text section that nothing else names; the
    words, how many of them .text names, and X. X returns to F's caller, v0 = 0x5A."""
    x = 0x1028
    words = boundary._probe_program([
        boundary._addiu(_A1, 0, taken_from), branch | ((x - 0x1018) >> 2),     # 0x1010 F
        boundary._addiu(_V0, 0, 0x20),
        boundary._addiu(_V0, 0, 0x7F), boundary._jr(_RA), _NOP,                # not taken
        boundary._addiu(_V0, _V0, 0x3A), boundary._jr(_RA), _NOP,              # 0x1028 X
    ])
    return words, (x - boundary._PROBE_BASE) // 4, x


#: How a straight line runs off the end of the .text section (_runs_off_the_named_code).
_WAYS_OFF = ("word", "call", "branch", "likely", "slot", "labelled slot", "later block")
#: SPECIAL function 0x05: no instruction (analyze.reserved_encoding).
_RESERVED = 0x00000005


def _runs_off_the_named_code(way: str, after: tuple[int, ...] | None = None
                             ) -> tuple[tuple[int, ...], int, int]:
    """F sets up its frame, v0 = 0x20, and its straight line runs off the end of the .text
    section to X, executable words that nothing else names; the words, how many of them .text
    names, and X. X takes the frame down and returns, v0 = 0x5A, unless ``after`` is given.

    ``way`` is what ends .text: a plain "word", a "call" that returns to X, a "branch" that a0 =
    0 does not take or a "likely" one, a branch whose "slot" stands after the section, a branch
    whose "labelled slot" F also jumps to, or a word in a body that owns a "later block" after X
    (a0 not 0 goes there, v0 = 0x7F)."""
    def branch(here: int, target: int, op: int = 0x05) -> int:                 # bne a0, $zero
        return boundary._i(op, 4, 0, (target - here - 4) >> 2)

    load, half = boundary._addiu(_V0, 0, 0x20), boundary._addiu(_V0, _V0, 0x10)
    named = {
        "word": [load, _NOP],
        "call": [boundary._beq(0, 0, 0x1018, 0x1028), _NOP,
                 boundary._jr(_RA), load,                                      # 0x1020 the callee
                 boundary._jal(0x1020), _NOP],
        "branch": [load, branch(0x101C, 0x1018), _NOP],
        "likely": [load, branch(0x101C, 0x1018, 0x15), boundary._addiu(_V0, 0, 0x7F)],
        "slot": [boundary._addiu(_V0, 0, 0x10), branch(0x101C, 0x1018)],
        "labelled slot": [boundary._addiu(_V0, 0, 0x10), branch(0x101C, 0x1028, 0x04), _NOP,
                          branch(0x1024, 0x1018, 0x04), half],
        "later block": [branch(0x1018, 0x1034), _NOP, load],
    }[way]
    leave = [boundary._lw(_RA, 0x1C, _SP), boundary._addiu(_V0, _V0, 0x3A),
             boundary._jr(_RA), boundary._addiu(_SP, _SP, 0x20)]
    body = [boundary._addiu(_SP, _SP, -0x20), boundary._sw(_RA, 0x1C, _SP), *named]  # 0x1010 F
    slot = [half] if way == "slot" else []
    later = [boundary._lw(_RA, 0x1C, _SP), boundary._addiu(_V0, 0, 0x7F), *leave[2:]]
    text_words = 4 + len(body)
    words = boundary._probe_program([*body, *slot, *(leave if after is None else after),
                                     *(later if way == "later block" else [])])
    return words, text_words, boundary._PROBE_BASE + 4 * (text_words + len(slot))


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the generated depth probe")
class RareShapeTests(unittest.TestCase):
    """Rare shapes of code, each translated and in the interpreter (#5961)."""

    def _run(self, words: tuple[int, ...], a0: int, codegen_args: tuple[str, ...] = (),
             text_words: int | None = None, data: tuple[int, int] | None = None
             ) -> tuple[int, str, dict[str, int]]:
        """A run's exit status, its output and what it printed of the registers."""
        with scratch_dir.TemporaryDirectory(prefix="rare_shape_") as tmp:
            exe, output = boundary._build_depth_probe(
                words, Path(tmp), codegen_args=codegen_args, text_words=text_words, data=data)
            if exe is None:
                self.fail(f"BUILD_FAILED\n{output}")
            return boundary._run_depth_probe(exe, a0)

    def _registers(self, words: tuple[int, ...], a0: int, codegen_args: tuple[str, ...] = (),
                   text_words: int | None = None) -> dict[str, int]:
        """r0..r31, hi and lo at the end of a run, and how many instructions it interpreted."""
        rc, output, fields = self._run(words, a0, codegen_args, text_words)
        self.assertEqual(rc, 0, output)
        return {name: fields[name] for name in
                ("interp", "hi", "lo", *(f"r{r}" for r in range(32)))}

    def _assert_as_interpreted(self, words: tuple[int, ...], entries: tuple[int, ...], v0: int,
                               v1: int, *, a0: int = 0, text_words: int | None = None,
                               also: tuple[tuple[str, ...], ...] = ()) -> None:
        """F and every other entry in the interpreter give v0 and v1; all of them translated, and
        F alone in the interpreter, end with the same registers."""
        every = (_F, *(f"--omit-aot=0x{entry:08x}" for entry in entries))
        expected = self._registers(words, a0, every, text_words)
        self.assertGreater(expected.pop("interp"), 0)
        self.assertEqual((expected["r2"], expected["r3"]), (v0, v1))
        for codegen_args in ((), (_F,), *also):
            with self.subTest(codegen_args=codegen_args):
                found = self._registers(words, a0, codegen_args, text_words)
                interpreted = found.pop("interp")
                if _F not in codegen_args:
                    self.assertEqual(interpreted, 0)
                self.assertEqual(found, expected)

    def test_a_stack_changed_and_changed_back_leaves_through_a_jump_table(self) -> None:
        # Before #5961 the load of the other stack released F's restore for good, translated and
        # in the interpreter, so P's own entry $sp was the chain's: v1 = _PROBE_SP - 0x20.
        for back in ("move", "load"):
            with self.subTest(back=back):
                words, entries = _there_and_back(back)
                self._assert_as_interpreted(words, entries, 0x5A, _PROBE_SP,
                                            also=(("--stack-census",),))

    def test_a_stack_left_again_by_a_copy_of_its_sp(self) -> None:
        # A copy of $sp that F took on the other stack leaves F's frame again once F is back in
        # it: F owes no restore, and P stays on that stack.
        for shape, back in (("move", "move"), ("move", "load"), ("addiu", "move"), ("slot", "move"),
                            ("again", "move"), ("known", "move"), ("j", "move")):
            with self.subTest(shape=shape, back=back):
                words, entries, sp = _leaves_again(shape, back)
                self._assert_as_interpreted(words, entries, 0x5A, sp,
                                            also=(("--stack-census",),) if shape == "move" else ())

    def test_a_copy_of_sp_that_one_of_two_ways_took_on_another_stack(self) -> None:
        # Only the way through the other stack makes the copy that stack's $sp.
        words, entries = _a_copy_one_way_takes_on_another_stack()
        for a0, v0, v1 in ((0, 0x5A, _PROBE_SP - 0x230), (1, 0x5B, _PROBE_SP)):
            with self.subTest(a0=a0):
                self._assert_as_interpreted(words, entries, v0, v1, a0=a0)

    def test_a_change_between_two_other_stacks_is_no_return(self) -> None:
        # F is back only at or above where it left its frame ($sp = _PROBE_SP - 0x20), whichever
        # way it goes from one other stack to the next, and however low the stack before it lay.
        for offsets in ((-0x400, -0x200), (-0x200, -0x400), (-0x400, -0x500, -0x300)):
            with self.subTest(offsets=offsets):
                words, entries = _through_other_stacks(*offsets)
                self._assert_as_interpreted(words, entries, 0x5A, _PROBE_SP + offsets[-1])

    def test_a_loaded_word_that_one_of_two_ways_replaced(self) -> None:
        # The marks generated code keeps end where the walk's and the interpreter's do.
        for by in ("call", "link"):
            words, entries = _one_way_loses_the_loaded_word(by)
            for a0, v0, v1 in ((0, 0x5A, _SWITCHED), (1, 0x5B, _PROBE_SP)):
                with self.subTest(by=by, a0=a0):
                    self._assert_as_interpreted(words, entries, v0, v1, a0=a0)

    def test_a_move_into_sp_that_one_of_two_ways_loaded(self) -> None:
        # Before #5961 the walk kept the loaded mark only where every way had it, so F restored
        # its entry $sp over the stack it had switched to, v1 = _PROBE_SP with a0 = 0 ("later").
        # Where the walk met the loading way first, F owed nothing on either way instead:
        # v1 = _SWITCHED with a0 = 1.
        for shape in ("plain", "later", "slots", "copy", "call"):
            words, entries = _one_way_loads(shape)
            for a0, v0, v1 in ((0, 0x5A, _SWITCHED), (1, 0x5B, _PROBE_SP)):
                with self.subTest(shape=shape, a0=a0):
                    self._assert_as_interpreted(words, entries, v0, v1, a0=a0,
                                                also=(("--stack-census",),) if shape == "plain"
                                                else ())

    def test_a_branch_into_code_outside_the_named_sections(self) -> None:
        # Before #5961 only a jump or a call gave such code a function, so the run stopped at
        # the branch.
        for name, branch in (("beq", 0x10A00000), ("beql", 0x50A00000), ("b", 0x10000000)):
            with self.subTest(name):
                words, text_words, x = _branch_out_of_the_named_code(branch, 0)
                self._assert_as_interpreted(words, (x,), 0x5A, _PROBE_SP, text_words=text_words)

    def test_code_that_runs_off_the_named_sections_goes_on(self) -> None:
        # Translated, F used to return to its caller at the end of .text with v0 = 0x20, or go on
        # in a later block of its own (v0 = 0x7F). Interpreted, it stopped there.
        for way in _WAYS_OFF:
            with self.subTest(way):
                words, text_words, x = _runs_off_the_named_code(way)
                self._assert_as_interpreted(
                    words, (x,), 0x5A, _PROBE_SP, text_words=text_words,
                    also={"word": (("--stack-census",),),
                          "branch": (("--region-split-threshold=0",),)}.get(way, ()))
        for way, v0 in (("labelled slot", 0x5A), ("later block", 0x7F)):
            with self.subTest(way, a0=1):
                words, text_words, x = _runs_off_the_named_code(way)
                self._assert_as_interpreted(words, (x,), v0, _PROBE_SP, a0=1, text_words=text_words)

    def test_an_entry_that_ends_text_in_a_branch_to_shared_words_goes_on(self) -> None:
        # F calls G, whose first line ends .text with a branch that a0 = 0 does not take. The words
        # it would go to come from a walk that entries share (#3462), which does not know G's exit.
        g, x = 0x103C, 0x1048
        words = boundary._probe_program([
            boundary._addu(_T9, _RA, 0), boundary._jal(g), _NOP,                             # 0x1010 F
            boundary._addu(_RA, _T9, 0), boundary._jr(_RA), _NOP,
            boundary._addiu(_V0, 0, 0x7F), boundary._jr(_RA), _NOP, boundary._jr(_RA), _NOP,  # 0x1028
            boundary._addiu(_V0, 0, 0x20), boundary._i(0x05, 4, 0, (0x1028 - g - 8) >> 2), _NOP,
            boundary._addiu(_V0, _V0, 0x3A), boundary._jr(_RA), _NOP])
        for a0, v0 in ((0, 0x5A), (1, 0x7F)):
            with self.subTest(a0=a0):
                self._assert_as_interpreted(words, (g, x), v0, _PROBE_SP, a0=a0,
                                            text_words=(x - boundary._PROBE_BASE) // 4)

    def test_code_that_runs_off_the_named_sections_into_no_code_stops_by_name(self) -> None:
        # The words after .text hold a reserved encoding, so the analysis withdraws them. The
        # translated body used to return to its caller there.
        for way in ("word", "call", "branch"):
            words, text_words, _x = _runs_off_the_named_code(way, (_RESERVED, _NOP))
            for codegen_args in ((), (_F,)):
                with self.subTest(way, codegen_args=codegen_args):
                    rc, output, _fields = self._run(words, 0, codegen_args, text_words)
                    self.assertNotEqual(rc, 0, output)
                    self.assertIn("SEMANTIC_BOUNDARY: incomplete-executable-span", output)

    def _assert_stops_at(self, stop: int, words: tuple[int, ...], text_words: int,
                         data: tuple[int, int] | None, *modes: tuple[str, ...]) -> None:
        """F translated (also with each of ``modes``) and in the interpreter ends the run with the
        same named stop at the same address."""
        for codegen_args in ((), (_F,), *modes):
            with self.subTest(codegen_args=codegen_args):
                rc, output, _fields = self._run(words, 0, codegen_args, text_words, data)
                self.assertNotEqual(rc, 0, output)
                self.assertIn(f"result=fetch-boundary fault_pc=0x{stop:08x} ", output)
                self.assertIn("SEMANTIC_BOUNDARY: incomplete-executable-span", output)

    def test_code_that_runs_off_into_data_or_the_end_stops_by_name(self) -> None:
        # Translated, F used to return to its caller there, v0 = 0x20, or run on into its later
        # block behind the data, v0 = 0x7F. The data would give v0 = 0x33 if it ran.
        data = (boundary._addiu(_V0, 0, 0x33),) * 4
        for way in _WAYS_OFF:
            with self.subTest(way):
                words, text_words, x = _runs_off_the_named_code(way, data)
                self._assert_stops_at(x, words, text_words,
                                      ((x - boundary._PROBE_BASE) // 4, len(data)))
        for name, after in (("the end", ()), ("padding, the end", (_NOP, _NOP))):
            with self.subTest(name):
                words, text_words, x = _runs_off_the_named_code("word", after)
                self._assert_stops_at(x, words, text_words, None)
        with self.subTest("padding, data"):
            words, text_words, x = _runs_off_the_named_code("word", (_NOP, _NOP, *data))
            self._assert_stops_at(x, words, text_words, (text_words + 2, len(data)),
                                  ("--stack-census",), ("--region-split-threshold=0",),
                                  ("--state-resume",))

    def test_padding_that_ends_the_code_stops_by_name_where_something_runs_it(self) -> None:
        # Such padding is a function of its own where a pointer in the data, a call or a jump
        # names it. It used to return to F's caller, or to F, whatever ran it.
        pad, load = 0x1028, [boundary._addiu(_V0, 0, 0x20), _NOP]
        line, jump = load * 3, [boundary._j(pad), _NOP, *load, boundary._jr(_RA), _NOP]
        call = [boundary._addu(_T9, _RA, 0), boundary._jal(pad), _NOP,
                boundary._addu(_RA, _T9, 0), boundary._jr(_RA), _NOP]
        for name, body, pointer in (("line", line, pad), ("jump", jump, pad), ("jump", jump, 0),
                                    ("call", call, 0)):
            with self.subTest(name, pointer=pointer):
                words = boundary._probe_program([*body, _NOP, _NOP, pointer])    # pad at 0x1028
                text_words = len(words) - 1
                self._assert_stops_at(pad + 8, words, text_words, (text_words, 1))

    def test_computed_transfers_to_final_nops_stop_at_the_same_word(self) -> None:
        # #6200. The reference is the fetch boundary in src/rt/guest_interp.c. Omit the
        # destination too so the interpreter runs the nops even if F hands off to dispatch.
        # Place .rodata above the null page (SR_PSP_UNMAPPED_END).
        pad, table = 0x1030, 0x10000
        base = boundary._i(0x0F, 0, _T0, table >> 16)
        load = boundary._lw(_T8, 0, _T0)
        jump = [base, load, boundary._jr(_T8), _NOP]
        call = [boundary._addu(_T9, _RA, 0), base, load, boundary._jalr(_T8), _NOP,
                boundary._addu(_RA, _T9, 0), boundary._jr(_RA), _NOP]
        for name, body, pointers in (
                ("jr", [*jump, _NOP, _NOP, boundary._jr(_RA), _NOP], (pad,)),
                ("jalr", call, (pad,)),
                ("table", [_NOP, _NOP, base, boundary._addiu(_T1, 0, 4),
                           boundary._addu(_T0, _T0, _T1), load,
                           boundary._jr(_T8), _NOP], (0x1000, pad + 4))):
            with self.subTest(transfer=name):
                text = boundary._probe_program([*body, _NOP, _NOP])
                data = (table - boundary._PROBE_BASE) // 4
                words = text + (_NOP,) * (data - len(text)) + pointers
                self._assert_stops_at(pad + 8, words, len(text), (data, len(pointers)),
                                      (_F, f"--omit-aot=0x{pointers[-1]:08x}"))
        # No pointer names the second nop here. Dispatch still misses and interprets it.
        words = boundary._probe_program([boundary._ori(_T8, 0, 0x1020), boundary._jr(_T8),
                                         _NOP, _NOP, _NOP])
        rc, output, _fields = self._run(words, 0)
        self.assertNotEqual(rc, 0, output)
        self.assertIn("DISPATCH_MISS_NEW[1]: target=0x00001020", output)
        self.assertIn("SEMANTIC_BOUNDARY: incomplete-executable-span", output)

    def test_a_guest_module_that_runs_off_its_named_sections_stops_as_a_jump_there_does(self) -> None:
        # A build owns only the named code of a guest module, so a `j` out of it stops by name.
        base = 0x2000
        load, leave = boundary._addiu(_V0, 0, 0x20), (boundary._addiu(_V0, _V0, 0x3A), boundary._jr(_RA), _NOP)
        caller = boundary._probe_program([boundary._ori(_T9, 0, base), boundary._jr(_T9), _NOP])
        for way, named, behind in (
                ("j", (load, boundary._j(base + 0xC), _NOP), leave), ("word", (load, _NOP), leave),
                ("branch", (load, boundary._i(0x05, 4, 0, -2), _NOP), leave),
                ("word, the end", (load, _NOP), ())):
            with self.subTest(way), scratch_dir.TemporaryDirectory(prefix="rare_shape_module_") as tmp:
                module = Path(tmp) / "module.elf"
                boundary._write_minimal_elf(module, (*named, *behind), base=base, exported_entries=(base,),
                                            text_words=len(named))
                rc, output, _fields = self._run(caller, 0, (f"--extra-elf={module}@0x{base:x}",))
                self.assertNotEqual(rc, 0, output)
                self.assertIn("SEMANTIC_BOUNDARY: incomplete-executable-span", output)


# --- every way back to a frame, and code a body holds twice (#5961, #5992, #5991) ---------------

#: A word, a transfer to a label (its encoder, from the word's address and the label's), or the
#: name of the word that follows.
Item = int | tuple[Callable[[int, int], int], str] | str


class Shape(NamedTuple):
    """A function F of its own in the image. ``entries`` are its other labels that are entries,
    and ``ends`` gives v0 and how far $sp ends above the caller's, for each a0 it is called with.
    ``resumed`` is a shape whose rest runs in the interpreter in every tier, and ``census`` one
    the stack census leaves to end like the others: it restores the entry $sp of a body that
    loads no $sp, and gives a body whose only load is its last write of $sp the walk's verdict."""
    code: list[Item]
    entries: tuple[str, ...]
    ends: tuple[tuple[int, int], ...]
    resumed: bool = False
    census: bool = True


def _to(target: str) -> list[Item]:
    """A computed jump to ``target``, as a jump table's."""
    return [(lambda _here, at: boundary._ori(_T9, 0, at), target), boundary._jr(_T9), _NOP]


def _j(target: str) -> Item: return (lambda _here, at: boundary._j(at), target)
def _jal(target: str) -> Item: return (lambda _here, at: boundary._jal(at), target)


def _branch(op: int, rs: int, rt: int, target: str) -> Item:
    return (lambda here, at: boundary._i(op, rs, rt, (at - here - 4) >> 2), target)


def _if_a0(target: str) -> Item: return _branch(0x05, _A0, 0, target)   # bne a0, $zero, target


#: F's prologue: a frame of 0x20 with $ra, and s1, a copy of $sp the frame walk does not follow.
_FRAME: list[Item] = [boundary._addiu(_SP, _SP, -0x20), boundary._sw(_RA, 0x1C, _SP),
                      boundary._ori(_S1, _SP, 0)]


#: An alloca that a load frees, through an address the frame walk does not follow either.
_ALLOCA: list[Item] = [boundary._sw(_SP, 0x10, _S1), boundary._addiu(_SP, _SP, -0x30),
                       boundary._lw(_SP, 0x10, _S1)]


def _leave(offset: int, *, by: str = "load") -> list[Item]:
    """To another stack, ``offset`` from $sp: by `lw sp`, or by a register F did not load."""
    if by == "argument":
        return [boundary._addiu(_T8, _SP, offset), boundary._ori(_A2, _T8, 0),
                boundary._addu(_SP, _A2, 0)]
    return [boundary._addiu(_T8, _SP, offset), boundary._sw(_T8, 0x10, _S1),
            boundary._lw(_SP, 0x10, _S1)]


def _epilogue(size: int, v0: int) -> list[Item]:
    """Free ``size`` bytes, with $ra in the frame's last word, and return."""
    return [boundary._lw(_RA, size - 4, _SP), boundary._addiu(_V0, _V0, v0), boundary._jr(_RA),
            boundary._addiu(_SP, _SP, size)]


_BELOW, _ABOVE = -0x200, 0x200


def _there_and_back_shapes(offset: int) -> dict[str, Shape]:
    """F runs G on another stack, ``offset`` away, comes back and leaves through a jump table to P,
    which frees the frame: v0 = 0x5A at the caller's $sp. Each way back but the first two also
    lowers $sp by 0x20."""
    moves: dict[str, tuple[list[Item], list[Item], int]] = {
        "move": ([boundary._addu(_S0, _SP, 0)], [boundary._addu(_SP, _S0, 0)], 0),
        "load": ([boundary._sw(_SP, 0x14, _S1)], [boundary._lw(_SP, 0x14, _S1)], 0),
        "addiu": ([boundary._addu(_S0, _SP, 0)], [boundary._addiu(_SP, _S0, -0x20)], 0x20),
        "addiu of a loaded word": ([boundary._sw(_SP, 0x14, _S1)],
                                   [boundary._lw(_A1, 0x14, _S1), boundary._addiu(_SP, _A1, -0x20)],
                                   0x20),
        "addiu of the entry $sp": ([boundary._addiu(_S0, _SP, 0x20)],
                                   [boundary._addiu(_SP, _S0, -0x40)], 0x20),
        "sum": ([boundary._addu(_S0, _SP, 0)],
                [boundary._addiu(_T0, 0, -0x20), boundary._addu(_SP, _T0, _S0)], 0x20),
        "difference": ([boundary._addu(_S0, _SP, 0)],
                       [boundary._addiu(_T0, 0, 0x20), boundary._subu(_SP, _S0, _T0)], 0x20),
    }
    return {name: Shape([*_FRAME, *keep, *_leave(offset), _jal("G"), _NOP, *back, *_to("P"),
                         "P", *_epilogue(0x20 + lowered, 0x3A)], ("P",), ((0x5A, 0),))
            for name, (keep, back, lowered) in moves.items()}


def _piece_shapes() -> dict[str, Shape]:
    """P is a piece of F, entered by a jump table in F's live frame, and hands on to Q, which frees
    it: v0 = 0x5A at the caller's $sp. P leaves for another stack and comes back."""
    save, load = boundary._sw(_SP, 0x14, _S1), boundary._lw(_SP, 0x14, _S1)
    away = [_jal("G"), _NOP]

    def piece(head: list[Item], *body: Item) -> Shape:
        return Shape([*_FRAME, *head, *_to("P"), "P", *body, _j("Q"), _NOP,
                      "Q", *_epilogue(0x20, 0x3A)], ("P", "Q"), ((0x5A, 0),))

    alloca: list[Item] = [boundary._addiu(_SP, _SP, -0x40)]
    return {
        # P has no frame of its own, so it comes back to exactly its entry $sp.
        "a piece without a frame, below": piece([], save, *_leave(_BELOW), *away, load),
        "a piece without a frame, above": piece([], save, *_leave(_ABOVE), *away, load),
        # It comes back above its entry $sp, past F's alloca, and frees that in the same move.
        "a piece that comes back above its entry": piece([save, *alloca], *_leave(_BELOW), *away, load),
        # The same by a register that P did not load.
        "a piece that comes back above its entry by a register": piece(
            [boundary._addu(_S0, _SP, 0), *alloca], *_leave(_BELOW), *away, boundary._addu(_SP, _S0, 0)),
        # It frees F's alloca first, so it leaves from above its entry $sp.
        "a piece that leaves from above its entry": piece(
            alloca, boundary._addiu(_SP, _SP, 0x40), save, *_leave(_BELOW), *away, load),
        # It frees the frame it was handed and takes it back by a load: that goes down, but not
        # below its entry $sp, so F's restore stands.
        "a piece that takes the frame it freed back": piece(
            [], *away, save, boundary._addiu(_SP, _SP, 0x20), load),
        # P frees F's alloca by a load, so it stands above its entry $sp, and pushes a frame of its
        # own. A copy it takes there is no other stack's, though P goes back down to it later.
        "a piece that goes back to a copy it took after a free": piece(
            [save, *alloca], *away, load, boundary._addiu(_SP, _SP, -0x80), boundary._addu(_S0, _SP, 0),
            boundary._addiu(_SP, _SP, 0x20), boundary._addiu(_SP, _S0, -0x20),
            boundary._addiu(_SP, _SP, 0xA0)),
        # It takes a copy above its entry $sp, comes back, frees past that copy and lowers $sp from it.
        "a piece that lowers $sp from above its entry": piece(
            [save, *alloca], *away, boundary._sw(_SP, 0x18, _S1), load, boundary._addu(_S0, _SP, 0),
            boundary._lw(_SP, 0x18, _S1), boundary._addiu(_SP, _SP, 0x48),
            boundary._addiu(_SP, _S0, -0x60), boundary._addiu(_SP, _SP, 0x60)),
        # It loads the $sp it has, pushes a frame of its own and leaves from there.
        "a piece that lowers $sp after a load": piece(
            [], save, load, boundary._addiu(_SP, _SP, -0x40), boundary._addu(_S0, _SP, 0),
            *_leave(_BELOW), *away, boundary._addu(_SP, _S0, 0), boundary._addiu(_SP, _SP, 0x40)),
        # The same with an alloca through a register, which is no switch.
        "a piece with an alloca after a load": piece(
            [], save, load, boundary._addiu(_T0, 0, 0x40), boundary._subu(_A1, _SP, _T0),
            boundary._addu(_SP, _A1, 0), *away, boundary._addiu(_SP, _SP, 0x40)),
    }


def _frame_shapes() -> dict[str, Shape]:
    """The rest of the rule for a frame that F leaves, or does not leave."""
    leaf = [boundary._lw(_RA, 0x1C, _S1), boundary._jr(_RA), boundary._addiu(_V0, 0, 0x5C)]
    hand_on = [_j("T"), _NOP, "T", boundary._lw(_RA, 0x1C, _S1), boundary._addiu(_SP, _SP, -0x20),
               boundary._sw(_RA, 0x1C, _SP), _j("U"), _NOP, "U", *_epilogue(0x20, 0x3B)]
    longjmp: list[Item] = [
        # O fills a jump buffer with its $sp and SETJMP's return address, and calls D, which jumps
        # back there with v0 = 0x20.
        *_FRAME, boundary._sw(_SP, 0x10, _S1), _jal("SETJMP"), _NOP,
        _branch(0x05, _V0, 0, "REST"), _NOP, _jal("D"), _NOP,
        "SETJMP", boundary._sw(_RA, 0x14, _S1), boundary._jr(_RA), boundary._addiu(_V0, 0, 0),
        "D", boundary._addiu(_SP, _SP, -0x60), boundary._lw(_RA, 0x14, _S1),
        boundary._lw(_SP, 0x10, _S1), boundary._jr(_RA), boundary._addiu(_V0, 0, 0x20),
        # O's rest moves its stack where D's frame was: an alloca, a copy of $sp, and its free.
        "REST", boundary._addiu(_SP, _SP, -0x40), boundary._addu(_S0, _SP, 0),
        boundary._addiu(_SP, _SP, -0x40), _jal("G"), _NOP, boundary._addu(_SP, _S0, 0),
        *_to("P"), "P", *_epilogue(0x60, 0x3A)]
    return {
        # F never leaves its frame. Only the run tells, under the census too, where a later word may
        # set $sp again: after the jump, taken to reach any label, and on one of two ways out.
        "an alloca freed by a load, then a jump table": Shape(
            [*_FRAME, _if_a0("ON"), _NOP, "ON", *_ALLOCA, _jal("G"), _NOP, *_to("P"),
             "P", *_epilogue(0x20, 0x3A)], ("P",), ((0x5A, 0),)),
        "an alloca freed by a load, then two ways out": Shape(
            [*_FRAME, *_ALLOCA, _jal("G"), _NOP, _if_a0("OUT"), _NOP, _j("P"), _NOP,
             "OUT", boundary._addu(_SP, _S1, 0), *_epilogue(0x20, 0x3B), "P", *_epilogue(0x20, 0x3A)],
            ("P",), ((0x5A, 0), (0x5B, 0))),
        # P follows, so F hands its frame on by running on into it.
        "back, then running on": Shape(
            [*_FRAME, boundary._addu(_S0, _SP, 0), *_leave(_BELOW), _jal("G"), _NOP,
             boundary._addu(_SP, _S0, 0), "P", *_epilogue(0x20, 0x3A)], ("P",), ((0x5A, 0),)),
        # F frees its frame in the move that brings it back, and makes another one to hand on.
        "back to the entry $sp, then a new frame": Shape(
            [*_FRAME, boundary._addiu(_S0, _SP, 0x20), *_leave(_BELOW), _jal("G"), _NOP,
             boundary._addu(_SP, _S0, 0), boundary._addiu(_SP, _SP, -0x20), *_to("P"),
             "P", *_epilogue(0x20, 0x3A)], ("P",), ((0x5A, 0),)),
        # F adds a negative size to $sp on the stack above, an alloca there, and is no nearer.
        "an alloca by a sum on the stack above": Shape(
            [*_FRAME, boundary._addu(_S0, _SP, 0), *_leave(_ABOVE), boundary._addiu(_T0, 0, -0x40),
             boundary._addu(_SP, _SP, _T0), _jal("G"), _NOP, boundary._addu(_SP, _S0, 0), *_to("P"),
             "P", *_epilogue(0x20, 0x3A)], ("P",), ((0x5A, 0),)),
        # An argument is no loaded word, so nothing says that F leaves; it comes back by a load.
        "up through an argument, back by a load": Shape(
            [*_FRAME, boundary._sw(_SP, 0x14, _S1), *_leave(_ABOVE, by="argument"), _jal("G"), _NOP,
             boundary._lw(_SP, 0x14, _S1), *_to("P"), "P", *_epilogue(0x20, 0x3A)],
            ("P",), ((0x5A, 0),)),
        # A load says that F leaves, so T stays on the stack below.
        "up through an argument, then down by a load for good": Shape(
            [*_FRAME, *_leave(_ABOVE, by="argument"), *_leave(2 * _BELOW), *_to("T"), "T", *leaf],
            ("T",), ((0x5C, _BELOW - 0x20),)),
        # Q, the second piece of F, leaves for the stack above and returns there.
        "a second piece that returns on the stack above": Shape(
            [*_FRAME, *_to("P"), "P", _j("Q"), _NOP, "Q", *_leave(_ABOVE), *leaf], ("P", "Q"),
            ((0x5C, _ABOVE - 0x20),), census=False),
        # The sum starts on the first stack below, not in F's frame.
        "from one stack below to the next by a sum": Shape(
            [*_FRAME, *_leave(_BELOW), boundary._addu(_S2, _SP, 0), boundary._addiu(_T0, 0, _BELOW),
             boundary._addu(_SP, _T0, _S2), *_to("T"), "T", *leaf], ("T",), ((0x5C, 2 * _BELOW - 0x20),)),
        # F lowers $sp from its own saved word without having left.
        "a loaded word lowered in the frame": Shape(
            [*_FRAME, boundary._sw(_SP, 0x14, _S1), boundary._addiu(_V0, 0, 0x20),
             boundary._lw(_A1, 0x14, _S1), boundary._addiu(_SP, _A1, -0x20), *_to("P"),
             "P", *_epilogue(0x40, 0x3A)], ("P",), ((0x5A, 0),), census=False),
        # F comes back and leaves again by a copy of $sp it took up there: T's frame on that
        # stack, which U frees, is T's to give back, so nothing F owed may come before it.
        "left again by a copy taken above": Shape(
            [*_FRAME, boundary._addu(_S0, _SP, 0), *_leave(_ABOVE), boundary._addu(_S2, _SP, 0),
             _jal("G"), _NOP, boundary._addu(_SP, _S0, 0), boundary._addu(_SP, _S2, 0), *hand_on],
            ("T", "U"), ((0x5B, _ABOVE - 0x20),)),
        # The rest of a frame that a longjmp returns into runs in the interpreter (#2016).
        "a longjmp, then the outer function's own moves": Shape(
            longjmp, ("D", "SETJMP", "P"), ((0x5A, 0),), resumed=True),
    }


def _held_code_shapes() -> dict[str, Shape]:
    """F's two ways join at J, an entry, so F holds J's code too: with a0 = 1 F branches to it, and
    with a0 = 0 it gets there by a `j`, by running on, or by a call that returns there (#5991)."""
    ways: dict[str, tuple[list[Item], int]] = {
        "j": ([boundary._addiu(_V0, _V0, 1), _j("J"), _NOP, _NOP], 0x12),
        "running on": ([boundary._addiu(_V0, _V0, 1)], 0x12),
        "a call": ([_jal("G"), _NOP], 0x20),
    }
    choose = [_if_a0("J"), boundary._addiu(_V0, 0, 0x11)]
    shapes = {}
    for name, (way, v0) in ways.items():
        # F frees an alloca, and J frees F's frame.
        shapes[f"{name} to a join, after an alloca"] = Shape(
            [*_FRAME, *_ALLOCA, *choose, *way, "J", *_epilogue(0x20, 0)], ("J",), ((v0, 0), (0x11, 0)))
        # F leaves for good and J, a leaf, stays there. With a0 = 2 F returns before that.
        shapes[f"{name} to a join, on another stack"] = Shape(
            [*_FRAME, boundary._addiu(_T0, 0, 2), _branch(0x05, _A0, _T0, "GO"), _NOP,
             boundary._addiu(_V0, 0, 0), *_epilogue(0x20, 0x33), "GO", *_leave(_BELOW),
             *choose, *way, "J", boundary._lw(_RA, 0x1C, _S1), boundary._jr(_RA), _NOP],
            ("J",), ((v0, _BELOW - 0x20), (0x11, _BELOW - 0x20), (0x33, 0)))
    # H owes its caller's $sp when it hands on to F. F leaves for good and goes round by `j F`, its
    # own entry, once: that jump releases H's restore, or the chain ends back at the caller's $sp.
    shapes["j to its own entry, on another stack"] = Shape(
        [boundary._addiu(_S0, 0, 1), boundary._addiu(_T8, _SP, _BELOW), boundary._addu(_S2, _RA, 0),
         boundary._sw(_T8, -8, _SP), boundary._addiu(_S1, _SP, -8), _j("LOOP"), _NOP,
         "LOOP", boundary._lw(_SP, 0, _S1), _branch(0x04, _S0, 0, "OUT"),
         boundary._addiu(_V0, _V0, 0x2D), boundary._addiu(_S0, _S0, -1), _j("LOOP"), _NOP,
         "OUT", boundary._addu(_RA, _S2, 0), boundary._jr(_RA), _NOP],
        ("LOOP",), ((0x5A, _BELOW),), census=False)
    return shapes


def _split_switches() -> dict[str, Shape]:
    """Issue #6201. Compare with the unsplit guest and the o32 callee-saved $sp rule."""
    shapes = {}
    for offset in (_BELOW, _ABOVE):
        for memory in (False, True):
            for cuts in range(8):
                code: list[Item] = [*_FRAME, boundary._addu(_S0, _SP, 0), boundary._sw(_SP, 0x14, _S1),
                        *_leave(offset)[:-1], boundary._lw(_A1, 0x10, _S1)]
                entries = []
                back = boundary._lw(_SP, 0x14, _S1) if memory else boundary._addu(_SP, _S0, 0)
                parts: list[list[Item]] = [[boundary._addu(_SP, _A1, 0), _jal("G"), _NOP], [back], _epilogue(0x20, 0x3A)]
                for bit, part in enumerate(parts):
                    if cuts & (1 << bit):
                        label = f"L{bit}"
                        entries.append(label)
                        code.extend([_j(label), _NOP, label])
                    code.extend(part)
                name = f"split {cuts:03b}, offset {offset}, memory {memory}"
                shapes[name] = Shape(code, tuple(entries) or ("F",), ((0x5A, 0),))
    for name, jump in (("jr", _to("P")), ("jalr zero", [_to("P")[0], (_T9 << 21) | 9, _NOP]),
                       ("branch", [_branch(4, 0, 0, "P"), _NOP]), ("fallthrough", [])):
        shapes[name] = Shape([*_FRAME, boundary._addu(_S0, _SP, 0), *_leave(_ABOVE),
                              _jal("G"), _NOP, *jump, "P", boundary._addu(_SP, _S0, 0),
                              *_epilogue(0x20, 0x3A)], ("P",), ((0x5A, 0),))
    for offset in (_BELOW, _ABOVE):
        shapes[f"back to entry {offset}"] = Shape(
            [*_FRAME, *_leave(offset), _j("P"), _NOP, "P", boundary._addiu(_SP, _S1, 32),
             boundary._lw(_RA, 28, _S1), boundary._jr(_RA), boundary._ori(_V0, 0, 7)],
            ("P",), ((7, 0),))
        for back in (False, True):
            # P leaves for good, either straight from the other stack or after coming back.
            restore = [boundary._addu(_SP, _S1, 0)] if back else []
            shapes[f"leave again {offset} {back}"] = Shape(
                [*_FRAME, *_leave(-offset), _j("P"), _NOP, "P", *restore,
                 *_leave(offset if back else 2 * offset), boundary._lw(_RA, 0x1C, _S1),
                 boundary._jr(_RA), boundary._ori(_V0, 0, 7)], ("P",), ((7, offset - 0x20),))
    return {**shapes, **_repeated_switches()}


def _repeated_switches() -> dict[str, Shape]:
    """F switches stacks twice, and a jump cuts one switch or both. Each has a frame of its own."""
    shapes = {}
    for first in (_BELOW, _ABOVE):
        for second in (_BELOW, _ABOVE):
            for memory, grown, cuts in itertools.product((False, True), (0, 0x20), (1, 2, 3)):
                code: list[Item] = list(_FRAME)
                entries = []
                for number, offset in enumerate((first, second)):
                    keep = boundary._sw(_SP, 0x14, _S1) if memory else boundary._addu(_S0, _SP, 0)
                    back = boundary._lw(_SP, 0x14, _S1) if memory else boundary._addu(_SP, _S0, 0)
                    code += [keep, *_leave(offset)[:-1], boundary._lw(_A1, 0x10, _S1),
                             boundary._addu(_SP, _A1, 0), _jal("G"), _NOP]
                    if cuts & (1 << number):
                        entries.append(f"L{number}")
                        code += [_j(entries[-1]), _NOP, entries[-1]]
                    code.append(back)
                    if number == 0 and grown:
                        code.append(boundary._addiu(_SP, _SP, -grown))
                name = f"twice, {first} then {second}, memory {memory}, grown {grown}, cuts {cuts:02b}"
                shapes[name] = Shape([*code, *_epilogue(0x20 + grown, 0x3A)], tuple(entries), ((0x5A, 0),))
            # The second time F leaves for good, to a stack where no piece of it began.
            shapes[f"back from {first}, then away to {second}"] = Shape(
                [*_FRAME, *_leave(first), _j("P"), _NOP, "P", boundary._addu(_SP, _S1, 0),
                 boundary._addiu(_SP, _SP, -0x20), *_leave(3 * second), _j("Q"), _NOP,
                 "Q", boundary._lw(_RA, 0x1C, _S1), boundary._jr(_RA), boundary._ori(_V0, 0, 7)],
                ("P", "Q"), ((7, 3 * second - 0x40),))
    return shapes


def _return_shapes() -> dict[str, Shape]:
    """#6201. The o32 caller observes the result of the guest instructions, including
    an allocation skipped on entry and a call that returns on another stack."""
    head: list[Item] = [*_FRAME, *_leave(_BELOW), _j("P"), _NOP, "P",
                        boundary._addu(_SP, _S1, 0), boundary._lw(_RA, 28, _SP),
                        boundary._ori(_V0, 0, 7), _j("R"), _NOP]
    free = boundary._addiu(_SP, _SP, 32)
    shapes = {
        "allocation before R": Shape(
            [*head, "down", boundary._addiu(_SP, _SP, -32), boundary._jr(_RA), free,
             "R", _branch(4, _A0, 0, "down"), _NOP, boundary._jr(_RA), free],
            ("P", "R"), ((7, -32), (7, 0))),
        "Q supplies R's stack": Shape(
            [*head, "R", boundary._addu(_S0, _RA, 0), _jal("Q"), _NOP,
             boundary._addu(_RA, _S0, 0), boundary._jr(_RA), _NOP,
             "Q", boundary._addiu(_T0, _SP, 32), boundary._sw(_T0, 0, _SP),
             boundary._lw(_SP, 0, _SP), boundary._jr(_RA), _NOP],
            ("P", "R", "Q"), ((7, 0),)),
    }
    # 80 ways to leave and come back, then 40 with a deeper frame and two switches.
    single = ((offset,) for offset in (_BELOW, -256, 256, _ABOVE))
    twice = itertools.product((_BELOW, _ABOVE), repeat=2)
    for offsets, back, cut in itertools.chain(itertools.product(single, range(4), range(5)),
                                              itertools.product(twice, range(2), range(5))):
        grown = 32 if len(offsets) == 2 else 0
        code: list[Item] = [*_FRAME, boundary._addu(_S0, _SP, 0)]
        entries = []
        if grown:
            code += [boundary._addiu(_SP, _S0, -grown), boundary._addu(_S0, _SP, 0)]
        for index, offset in enumerate(offsets):
            code += [boundary._sw(_SP, 0x14, _S1), *_leave(offset)[:-1], boundary._lw(_A1, 0x10, _S1)]
            restore = ([boundary._addiu(_SP, _S0, -16), boundary._addiu(_SP, _SP, 16)],
                       [boundary._addu(_SP, _S0, 0)], [boundary._lw(_SP, 0x14, _S1)],
                       [boundary._addiu(_SP, _S1, 0)])[back]
            steps: list[Item] = [boundary._addu(_SP, _A1, 0), _jal("G"), _NOP, *restore]
            label = f"L{index}"
            entries.append(label)
            at, slot = ((0, True), (1, False), (3, False), (3, True), (len(steps), False))[cut]
            code += [*steps[:at], _j(label), steps[at] if slot else _NOP, label, *steps[at + slot:]]
        shapes[f"return {offsets}, back {back}, cut {cut}"] = Shape(
            [*code, *_epilogue(32 + grown, 0x3A)], tuple(entries), ((0x5A, 0),))
    return shapes


def _stack_shapes() -> dict[str, Shape]:
    shapes = {f"back from {'below' if offset < 0 else 'above'}, {name}": shape
              for offset in (_BELOW, _ABOVE) for name, shape in _there_and_back_shapes(offset).items()}
    return {**shapes, **_piece_shapes(), **_frame_shapes(), **_held_code_shapes(), **_split_switches()}


def _image_of(shapes: dict[str, Shape]
              ) -> tuple[tuple[int, ...], tuple[int, ...], tuple[int, ...], tuple[int, ...]]:
    """One image with every shape: the words, and the address of each F, of the first of each
    shape's other entries, and of all of those.

    The entry body calls the F that a0 / 4 numbers with a0 % 4 and copies $sp to v1 when it
    returns. G, which they all call, sets v0 to 0x20."""
    count = len(shapes)
    out = 3 + 7 * count
    entry: list[Item] = [boundary._i(0x00, 0, _A0, (_T1 << 11) | (2 << 6) | 0x02),   # srl t1, a0, 2
                         boundary._i(0x0C, _A0, _A0, 3)]                              # andi a0, a0, 3
    for number in range(count):
        entry += [boundary._addiu(_T0, 0, number), _branch(0x04, _T1, _T0, f"CALL {number}"), _NOP]
    entry += [boundary._BREAK]
    for number in range(count):
        entry += [f"CALL {number}", _jal(f"F {number}"), _NOP, _branch(0x04, 0, 0, "OUT"), _NOP]
    entry += ["OUT", boundary._jr(_RA), boundary._addu(3, _SP, 0),
              "G", boundary._jr(_RA), boundary._addiu(_V0, 0, 0x20)]
    assert out == sum(not isinstance(item, str) for item in entry) - 4, "the entry body's size moved"

    def local(number: int, label: str) -> str: return label if label == "G" else f"{label} {number}"

    items, firsts, others = list(entry), [], ["G"]
    for number, shape in enumerate(shapes.values()):
        items.append(f"F {number}")
        items += [local(number, item) if isinstance(item, str) else
                  (item[0], local(number, item[1])) if isinstance(item, tuple) else item
                  for item in shape.code]
        firsts.append(local(number, shape.entries[0]))
        others += [local(number, label) for label in shape.entries]
    items += [word for label in others for word in (_jal(label), _NOP)]      # each is an entry
    labels: dict[str, int] = {}
    at = boundary._PROBE_BASE
    for item in items:
        if isinstance(item, str):
            labels[item] = at
        else:
            at += 4
    words: list[int] = []
    for item in items:
        if isinstance(item, tuple):
            words.append(item[0](boundary._PROBE_BASE + 4 * len(words), labels[item[1]]))
        elif isinstance(item, int):
            words.append(item)
    return (tuple(words), tuple(labels[f"F {number}"] for number in range(count)),
            tuple(labels[label] for label in firsts), tuple(labels[label] for label in others))


class _Words:
    """An image of ``words`` from 0x1000."""

    def __init__(self, words: list[int]) -> None:
        self.words = words

    def read_at_vaddr(self, address: int, size: int) -> bytes | None:
        index = (address - 0x1000) // 4
        return self.words[index].to_bytes(size, "little") if 0 <= index < len(self.words) else None


class ReturnNoteTests(unittest.TestCase):
    """Which returns keep the guest's $sp for a call whose stack switch a jump cut (#6201): all but
    those of a body that one look shows to end on the $sp it got."""

    def test_only_a_plain_function_needs_no_note(self) -> None:
        down, up, more = (boundary._addiu(_SP, _SP, n) for n in (-0x20, 0x20, 0x30))
        back, call = boundary._jr(_RA), boundary._jal(0x1100)

        def when_zero(at: int, target: int) -> int:   # beq a0, $zero, target
            return boundary._beq(_A0, 0, at, target)

        plain: dict[str, list[int]] = {
            "a leaf": [back, _NOP],
            "a frame freed in the slot": [down, back, up],
            "a frame freed before the return": [down, up, back, _NOP],
            "two ways out": [down, when_zero(0x1004, 0x1018), _NOP, back, up, _NOP, back, up],
            "a frame made after two words": [_NOP, _NOP, down, back, up],
            "a word that names $sp": [boundary._addu(_S0, _SP, 0), boundary._sw(_SP, 0x10, _A0), back, _NOP],
        }
        noted = {
            "a call without a frame": [call, _NOP, back, _NOP],
            "a call with a frame": [down, call, _NOP, back, up],
            "a free after a call": [down, call, _NOP, up, back, _NOP],
            "a call after two words": [_NOP, _NOP, down, call, _NOP, back, up],
            "another piece's frame": [boundary._lw(_RA, 0x1C, _SP), back, up],
            "another size": [down, call, _NOP, back, more],
            "no free": [down, call, _NOP, back, _NOP],
            "a return before the frame": [when_zero(0x1000, 0x1014), _NOP, down, back, up, back, _NOP],
            "a frame made on one way": [when_zero(0x1000, 0x100C), _NOP, down, call, _NOP, back, up],
            "a loop to the entry": [down, when_zero(0x1004, 0x1000), _NOP, back, up],
            "a way in after the free": [down, when_zero(0x1004, 0x1010), _NOP, up, back, _NOP],
            "code after the free": [down, up, when_zero(0x1008, 0x1014), _NOP, _NOP, back, _NOP],
            "a free on the way to a loop": [down, call, _NOP, when_zero(0x100C, 0x1004), up, back, up],
            "two frames": [down, down, call, _NOP, back, up],
            "a move": [down, boundary._addu(_FP, _SP, 0), call, _NOP, boundary._addu(_SP, _FP, 0), back, up],
        }
        for expected, bodies in ((0, plain), (1, noted)):
            for name, words in bodies.items():
                with self.subTest(name):
                    text = "\n".join(codegen.emit_function(
                        _Words(words), 0x1000, [(0x1000, 0x1000 + 4 * len(words))], {0x1000, 0x1100}))
                    self.assertIn("SR_AOT_RETURN_CAPTURE", text)
                    self.assertEqual("sr_note_stack_return(s);" in text, bool(expected), text)


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the generated depth probe")
class StackShapeTests(unittest.TestCase):
    """Each shape of _stack_shapes, translated and in the interpreter.

    With every F and every other entry in the interpreter nothing but the guest's own
    instructions sets $sp, so that run is what a PSP does. What it ends with is also what the
    calling convention says: a function gives $sp back as it got it, unless it left for another
    stack for good. Every mix of translated and interpreted bodies has to end like it.
    """

    shapes: dict[str, Shape]
    words: tuple[int, ...]
    functions: tuple[int, ...]
    firsts: tuple[int, ...]
    others: tuple[int, ...]
    but_the_first: tuple[int, ...]

    @classmethod
    def setUpClass(cls) -> None:
        cls.shapes = _stack_shapes()
        cls.words, cls.functions, cls.firsts, cls.others = _image_of(cls.shapes)
        cls.but_the_first = tuple(entry for entry in (*cls.functions, *cls.others)
                                  if entry not in cls.firsts)

    def _runs(self, omitted: tuple[int, ...] = (), extra: tuple[str, ...] = (),
              mutate: dict[str, tuple[str, str]] | None = None,
              only: tuple[str, ...] = ()) -> dict[tuple[str, int], dict[str, int]]:
        """The registers each shape ends with for each a0, by one build of the image."""
        results = {}
        with scratch_dir.TemporaryDirectory(prefix="stack_shapes_") as tmp:
            exe, output = boundary._build_depth_probe(
                self.words, Path(tmp), mutate=mutate,
                codegen_args=(*extra, *(f"--omit-aot=0x{entry:08x}" for entry in omitted)))
            if exe is None:
                self.fail(f"BUILD_FAILED\n{output}")
            for number, (name, shape) in enumerate(self.shapes.items()):
                for a0 in range(len(shape.ends)) if not only or name in only else ():
                    rc, output, fields = boundary._run_depth_probe(exe, 4 * number + a0)
                    self.assertEqual(rc, 0, f"{name}, a0 = {a0}\n{output}")
                    results[name, a0] = {field: fields[field] for field in
                                         ("interp", "hi", "lo", *(f"r{r}" for r in range(32)))}
                    if "drain" in fields:
                        results[name, a0].update(drain=fields["drain"], split=fields["split"])
        return results

    def test_every_mix_of_translated_and_interpreted_code_ends_alike(self) -> None:
        every = (*self.functions, *self.others)
        expected = self._runs(every)
        for name, shape in self.shapes.items():
            for a0, (v0, moved) in enumerate(shape.ends):
                with self.subTest(name, a0=a0, interpreted="everything"):
                    found = expected[name, a0]
                    self.assertGreater(found.pop("interp"), 0)
                    self.assertEqual((found["r2"], found["r3"]), (v0, _PROBE_SP + moved))
        tiers = (("nothing", (), ()), ("each F", self.functions, ()), ("the first piece", self.firsts, ()),
                 ("every piece", self.others, ()), ("all but the first piece", self.but_the_first, ()),
                 ("nothing, resume", (), ("--state-resume",)),
                 ("nothing, census", (), ("--stack-census",)))
        with ThreadPoolExecutor(max_workers=os.cpu_count()) as pool:
            runs = list(pool.map(lambda tier: self._runs(*tier[1:]), tiers))
        for (tier, omitted, extra), run in zip(tiers, runs, strict=True):
            for (name, a0), found in run.items():
                shape = self.shapes[name]
                if "--stack-census" in extra and not shape.census:
                    continue
                with self.subTest(name, a0=a0, interpreted=tier):
                    interpreted = found.pop("interp")
                    if not omitted and not shape.resumed:
                        self.assertEqual(interpreted, 0)
                    self.assertEqual(found, expected[name, a0])

    def test_equivalent_stack_switches(self) -> None:
        # MIPS32 Volume II, ADD(U), SUBU, AND, OR, ORI, XOR, XORI, ADDIU and the shifts: each word here
        # copies a1. #6201 and ARCHITECTURE.md ask for the guest's $sp at the return and refuse a
        # direct save while the cut switch is live. These are synthetic cases.
        def alu(fn: int, rs: int, rt: int) -> int: return boundary._i(0, rs, rt, _SP << 11 | fn)
        copies = (boundary._addu(_SP, _A1, 0), boundary._ori(_SP, _A1, 0), boundary._addiu(_SP, _A1, 0),
                  alu(0x25, _A1, 0), alu(0x25, _A1, _A1), alu(0x24, _A1, _A1),
                  *(alu(fn, 0, _A1) for fn in (0x00, 0x02, 0x03)))

        def memory(op: int, offset: int, base: int, rt: int = _SP) -> int: return boundary._i(op, base, rt, offset)
        stored = boundary._sw(_A1, 16, _SP)
        # The frame walk follows few of these. After the first row (the last two of it are no copies: a maximum,
        # and an `ori` of a bit that is set already) they name $sp as an operand too, or as their destination in
        # another field than most, or keep a part of it. Each gives $sp the address in a1 (#6201); the words
        # before it prepare that.
        rarer: dict[str, tuple[list[Item], int]] = {
            "xori": ([], boundary._i(0x0E, _A1, _SP, 0)), "xor zero": ([], alu(0x26, _A1, 0)),
            "add": ([], alu(0x20, 0, _A1)), "subu zero": ([], alu(0x23, _A1, 0)),
            "max": ([], alu(0x2C, _A1, _A1)), "ori": ([], boundary._ori(_SP, _A1, 0x20)),
            "ins 32": ([], 0x7CBDF804), "ins 28": ([], 0x7CBDD804),          # ins sp, a1, 0, size
            "wsbw": ([0x7C0528E0], 0x7C05E8E0), "wsbh": ([0x7C0528A0], 0x7C05E8A0),
            "movn": ([], alu(0x0B, _A1, _SP)),                                # movn sp, a1, sp
            "subu": ([boundary._addu(_A1, _A1, _SP)], alu(0x23, _A1, _SP)),
            "xor": ([boundary._i(0, _A1, _SP, _A1 << 11 | 0x26)], alu(0x26, _SP, _A1)),
            "lw": ([stored], memory(0x23, 16, _SP)), "ll": ([stored], memory(0x30, 16, _SP)),
            "lwr": ([stored], memory(0x26, 16, _SP)), "lwl": ([stored], memory(0x22, 19, _SP)),
            # A word at an odd address: each half of the pair keeps what the other one loads.
            "lwl then lwr": ([memory(0x2A, 20, _SP, _A1), memory(0x2E, 17, _SP, _A1), memory(0x22, 20, _S1)],
                             memory(0x26, 17, _S1)),
            "lwr then lwl": ([memory(0x2A, 22, _SP, _A1), memory(0x2E, 19, _SP, _A1), memory(0x26, 19, _S1)],
                             memory(0x22, 22, _S1)),
        }
        # An adjustment keeps the frame, so a save at the next piece must still be possible.
        adjusts: dict[str, tuple[list[Item], int]] = {
            "aligned by ins": ([], 0x7C1D2804),                               # ins sp, zero, 0, 6
            "aligned by and": ([boundary._addiu(_A1, 0, -0x40)], alu(0x24, _SP, _A1)),
            "alloca": ([boundary._addiu(_A1, 0, 0x40)], alu(0x23, _SP, _A1)),
        }
        shapes = {name: Shape([*_FRAME, *before, _j("P"), word, "P", _jal("G"), _NOP, boundary._ori(_SP, _S1, 0),
                               *_epilogue(32, 0x3A)], ("P",), ((0x5A, 0),))
                  for name, (before, word) in adjusts.items()}
        for offset in (_BELOW, _ABOVE):
            backs = (boundary._addu(_SP, _S1, 0), boundary._ori(_SP, _S1, 0),
                     boundary._addiu(_SP, _SP, -offset))
            loaded: list[Item] = [stored, boundary._lw(_A1, 16, _SP)]
            # Of its 32 bytes F frees only 16 in some: then the guest's own $sp is right at the return, and the
            # one that a tier would give back is not.
            switches: list[tuple[str, list[Item], list[Item], int, int]] = [
                *((f"load={bool(load)} out={copy:08x}", load, [_j("P"), copy], back, 32)
                  for load, copy, back in itertools.product(([], loaded), copies, backs)),
                *((name, before, [_j("P"), word], backs[2], 16) for name, (before, word) in rarer.items()),
                *((f"{name} before the jump", before, [word, _j("P"), _NOP], backs[1], 32)
                  for name, (before, word) in rarer.items())]
            for name, before, leave, back, freed in switches:
                code: list[Item] = [*_FRAME, boundary._addiu(_A1, _SP, offset), *before, *leave,
                                    "P", _jal("G"), _NOP, back, *_epilogue(32, 0x3A)[:-1],
                                    boundary._addiu(_SP, _SP, freed)]
                shapes[f"{offset} {name} back={back:08x}"] = Shape(code, ("P",), ((0x5A, freed - 32),))
        self.shapes = shapes
        self.words, functions, pieces, others = _image_of(shapes)
        tiers: tuple[tuple[tuple[int, ...], tuple[str, ...]], ...] = (
            ((), ()), ((), ("--promote-registers",)), (functions, ()), (pieces, ()), ((*functions, *others), ()))
        for omitted, extra in tiers:
            for (name, _), found in self._runs(omitted, extra).items():
                with self.subTest(shape=name, omitted=omitted[:1], extra=extra):
                    self.assertEqual((found["r2"], found["r3"]), (0x5A, _PROBE_SP + shapes[name].ends[0][1]))
                    self.assertEqual(found["interp"] > 0, bool(omitted))
        with scratch_dir.TemporaryDirectory(prefix="switch_") as tmp:
            exe, output = boundary._build_depth_probe(self.words, Path(tmp), codegen_args=("--state-resume",))
            if exe is None:
                self.fail(output)
            for i, name in enumerate(shapes):
                with self.subTest(parked=name):
                    # Start at F. An outer tail drain would refuse even a sound descriptor.
                    rc, output, fields = boundary._run_depth_probe(exe, 0, "describe", hex(functions[i]))
                    for pc in (pieces[i], others[0]):
                        self.assertIn(f"PARKED {pc:x} " + ("ok" if name in adjusts else
                                      "tail-chain-live frame 0 has a stack switch in progress"), output)
                    self.assertEqual((rc, fields.get("r29")), (0, _PROBE_SP + shapes[name].ends[0][1]), output)

    def test_guest_sp_at_return(self) -> None:
        self.shapes = _return_shapes()
        self.words, functions, firsts, others = _image_of(self.shapes)
        for omitted in ((), functions, firsts, others, (*functions, *others)):
            for (name, a0), found in self._runs(omitted).items():
                with self.subTest(name, a0=a0, omitted=len(omitted)):
                    v0, moved = self.shapes[name].ends[a0]
                    self.assertEqual((found["r2"], found["r3"]), (v0, _PROBE_SP + moved))

    def test_split_switches_across_branch_entries(self) -> None:
        # Splitting also cuts the outer probe into pieces. Compare like callers.
        extra = ("--region-split-threshold=1", "--state-resume")
        every = (*self.functions, *self.others)
        expected = self._runs(every, extra)
        for key, found in self._runs(extra=extra).items():
            with self.subTest(shape=key):
                self.assertEqual(found.pop("interp") > 0, self.shapes[key[0]].resumed)
                self.assertGreater(expected[key].pop("interp"), 0)
                self.assertEqual(found, expected[key])

    def test_each_part_of_the_rule_decides_a_shape(self) -> None:
        """Check the return, the switch or the drain before the return note can mask a fault.
        "generated" runs every body translated, "census" under the
        stack census, "interpreted" each F in the interpreter, "piece" the first piece of each and
        "the rest" all but that piece; recomp.h's rule is mutated for generated code alone, since
        the interpreter's own copy of the header is not."""
        kept = "if ((from < after ? from : after) <= entry && (from < after ? after : from) >= *left) {"
        copied = "return named == SR_TAIL_RELEASES_ALL || sp >= entry;"
        returns: tuple[tuple[str, str, str, str, str, str, int], ...] = (
            ("a transfer forgets the frame", "generated", "guest_interp.c",
             "\n        sr_note_stack_handoff(s, next.has_restore == SR_TAIL_OWES);", "", "split 010, offset -512, memory False", _BELOW - 0x20),
            ("a move from above cannot leave", "generated", "recomp.h",
             "(after < before || after > call->call_sp)", "(after < before)",
             "split 010, offset 512, memory False", _ABOVE - 0x20),
            ("a move from below cannot leave", "generated", "recomp.h",
             "(after < before || after > call->call_sp)", "(after > call->call_sp)",
             "split 010, offset -512, memory False", _BELOW - 0x20),
        )
        ranges = (
            ("the bottom of the old frame is outside it", "generated", "recomp.h",
             "after < call->left_sp || after > call->call_sp", "after <= call->left_sp || after > call->call_sp",
             "split 010, offset -512, memory False", _BELOW - 0x20),
            ("the top of the old frame is outside it", "generated", "recomp.h",
             "after < call->left_sp || after > call->call_sp", "after < call->left_sp || after >= call->call_sp",
             "back to entry 512", _ABOVE - 0x20),
            ("a second switch keeps the first one's frame", "generated", "recomp.h",
             "        call->left_sp = before;", "        if (!call->left_sp) call->left_sp = before;",
             "twice, -512 then -512, memory False, grown 32, cuts 10",
             _BELOW - 0x40),
        )
        returns += (
            # Such a call ends with the $sp the guest had at its return, not with one a piece owes.
            ("the end of the call gives nothing back", "generated", "recomp.c",
             "if (boundary->flags & SR_BOUNDARY_SP_RETURNED) s->r[29] = boundary->left_sp;", "",
             "split 010, offset -512, memory False", _BELOW - 0x20),
            ("a return hides the guest's $sp", "generated", "codegen.py",
             'note = "sr_note_stack_return(s); " if own_sp else ""', 'note = ""',
             "split 110, offset -512, memory False", -0x20),
            ("a piece that frees another's frame counts as a whole function", "generated", "codegen.py",
             "if not any(part[3] for part in parts):", "if not any(part[1] for part in parts):",
             "split 110, offset -512, memory False", -0x20),
            ("the end of a chain hides the guest's $sp", "the rest", "guest_interp.c",
             "    sr_note_stack_return(s);\n", "", "split 110, offset 512, memory False", _ABOVE - 0x20),
            ("the census hides the guest's $sp", "census", "codegen.py",
             '        "    sr_note_stack_return(s);\\n"\n', "", "split 010, offset -512, memory False",
             _BELOW - 0x20),
            ("an outer piece's $sp replaces the guest's", "census", "recomp.h",
             "(call->flags & SR_BOUNDARY_SP_RETURNED)) return;",
             "0) return;", "split 011, offset -512, memory False", -0x20),
        )
        drains = (
            # The frame walk and the emitter agree which edges leave a body.
            ("a j to code the body holds is no exit", "generated", "codegen.py",
             "if op == 2 and edges is not None and edges.jumps_out(addr, jump_target(addr, w)):",
             "if False:", "j to a join, after an alloca", -0x20),
            ("a j to the body's own entry is no exit", "generated", "codegen.py",
             "if op == 2 and edges is not None and edges.jumps_out(addr, jump_target(addr, w)):",
             "if False:", "j to its own entry, on another stack", 0),
            ("running on into code the body holds is no exit", "generated", "codegen.py",
             "if edges is not None and after in insns and edges.continuations.get(addr) == after:",
             "if False:", "running on to a join, after an alloca", -0x20),
            ("running on into another entry is a return", "generated", "codegen.py",
             "returns=exit_at is None and (edges is None or edges.continuations.get(here) != addr))",
             "returns=exit_at is None)", "back, then running on", -0x20),
            # The rule both tiers call.
            ("only the place it lands counts", "generated", "recomp.h", kept,
             "if (after <= entry && after >= *left) {", "back from below, addiu", -0x40),
            ("no way back from above", "generated", "recomp.h", kept,
             kept.replace("if (", "if (before <= entry && ", 1), "back from above, move", -0x20),
            ("a load while away releases nothing", "generated", "recomp.h",
             "} else if (loaded || (*verdict == SR_TAIL_RELEASES && after >= entry)) {",
             "} else if (*verdict == SR_TAIL_RELEASES && after >= entry) {",
             "up through an argument, then down by a load for good", 0),
            ("a move above the entry keeps the bound of the load before it", "generated", "recomp.h",
             "} else if (loaded || (*verdict == SR_TAIL_RELEASES && after >= entry)) {", "} else if (loaded) {",
             "a piece that comes back above its entry by a register", -0x20),
            ("a sum starts from its first operand", "generated", "recomp.h",
             "return to_a <= to_b ? a : b;", "return a;", "from one stack below to the next by a sum", 0),
            ("a sum starts where it lands", "generated", "recomp.h",
             "return to_a <= to_b ? a : b;", "return sp;", "back from below, sum", -0x40),
            ("the entry $sp is outside the frame", "generated", "recomp.h", kept,
             kept.replace("<= entry", "< entry"), "back to the entry $sp, then a new frame", -0x20),
            ("away from the frame every restore is void", "generated", "recomp.h",
             "*named = after >= entry ? after : SR_TAIL_RELEASES_ALL;", "*named = SR_TAIL_RELEASES_ALL;",
             "a piece that comes back above its entry", -0x20),
            ("what a body pushes after a load is not its frame", "generated", "recomp.h",
             "if (before < *left && *named != SR_TAIL_RELEASES_ALL) *left = before;", "(void)before;",
             "a piece that lowers $sp after a load", -0x20),
            ("an alloca through a register is a switch", "generated", "recomp.h",
             "} else if (loaded || (*verdict == SR_TAIL_RELEASES && after >= entry)) {", "} else {",
             "a piece with an alloca after a load", -0x20),
            ("a load down to the entry $sp voids every restore", "generated", "recomp.h",
             "if (after < before && after < named) return SR_TAIL_RELEASES_ALL;",
             "if (after < before) return SR_TAIL_RELEASES_ALL;",
             "a piece that takes the frame it freed back", -0x20),
            # The rule for a copy of $sp, which both tiers call too.
            ("a copy of $sp taken above is no loaded word", "generated", "recomp.h", copied,
             "return named == SR_TAIL_RELEASES_ALL;", "left again by a copy taken above", _ABOVE - 0x40),
            ("a copy of $sp is a loaded word on the body's own stack", "generated", "recomp.h", copied,
             "return 1;", "a piece that goes back to a copy it took after a free", -0x20),
            # What generated code gives that rule.
            ("a loaded word lowered in the frame is a switch", "generated", "codegen.py",
             'below = ("s->r[29] < _sp_load" if moved == 29 else', 'below = ("s->r[29] < _sp_load" if True else',
             "a loaded word lowered in the frame", -0x40),
            ("a move above the entry leaves no trace", "generated", "codegen.py",
             'above = "if (s->r[29] > _sp_entry) _sp_left = _sp_load;"', 'above = ";"',
             "up through an argument, back by a load", -0x20),
            ("a move on the other stack counts as leaving again", "generated", "codegen.py",
             "if (_sp_left == 0u) _sp_left = _sp_load;", "_sp_left = _sp_load;",
             "an alloca by a sum on the stack above", -0x20),
            ("a loaded word above the entry points below the frame", "generated", "codegen.py",
             " && {R(moved)} < _sp_entry)", ")", "a piece that lowers $sp from above its entry", -0x20),
            # Which bodies keep the run-time verdict under the census.
            ("a computed jump after a load is judged by the walk", "census", "codegen.py",
             "            jumps_away |= rs(w) != 31 and _STAYED not in after[0]\n", "",
             "an alloca freed by a load, then a jump table", -0x20),
            ("a body that sets $sp again is judged by the walk", "census", "codegen.py",
             "notes.later = bool(again) or jumps_away", "notes.later = jumps_away",
             "an alloca freed by a load, then two ways out", -0x20),
            # The same in the interpreter.
            ("an interpreted body never comes back", "interpreted", "guest_interp.c",
             "    if (sets) {\n", "    if (0) {\n", "back from above, move", -0x20),
            ("an interpreted sum starts where it lands", "interpreted", "guest_interp.c",
             "*from = sr_sp_sum_from(s->r[29], s->r[rs], s->r[rt]);", "*from = s->r[29];",
             "back from below, difference", -0x40),
            ("an interpreted move on the other stack counts as leaving again", "interpreted",
             "guest_interp.c", "    if (*left_sp == 0u) *left_sp = before;\n", "    *left_sp = before;\n",
             "an alloca by a sum on the stack above", -0x20),
            ("an interpreted loaded word lowered in the frame is a switch", "interpreted", "guest_interp.c",
             "    if (sets && write != SR_SP_WRITE_REPLACE && (from >= before || from >= *frame_sp) &&\n"
             "        after < before && after < *frame_sp) return;\n", "",
             "a loaded word lowered in the frame", -0x40),
            ("an interpreted move above the entry leaves no trace", "interpreted", "guest_interp.c",
             "        if (sets && after > *frame_sp) *left_sp = before;\n", "",
             "up through an argument, back by a load", -0x20),
            ("an interpreted load down to the entry $sp voids every restore", "piece", "guest_interp.c",
             "const uint32_t bound = frame_sp == NULL || after < *frame_sp ?",
             "const uint32_t bound = frame_sp == NULL || after < before ?",
             "a piece that takes the frame it freed back", -0x20),
            ("an interpreted copy of $sp is a loaded word on the run's own stack", "piece", "guest_interp.c",
             "return loaded_sp && frame_sp != NULL && sr_sp_may_be_away(*frame_sp, s->r[29], release_sp);",
             "return loaded_sp;", "a piece that goes back to a copy it took after a free", -0x20),
            ("an interpreted loaded word above the entry points below the frame", "piece", "guest_interp.c",
             "(from >= before || from >= *frame_sp) &&", "from >= before &&",
             "a piece that lowers $sp from above its entry", -0x20),
            ("an interpreted return from the stack above says nothing", "the rest", "guest_interp.c",
             "                    note_step_return(tail_step, loaded_sp, release_sp);\n"
             "                    return SR_GUEST_INTERP_CALL_RETURN;\n",
             "                    return SR_GUEST_INTERP_CALL_RETURN;\n",
             "a second piece that returns on the stack above", 0),
        )

        mutants = returns + ranges + drains

        def options(tier: str) -> tuple[tuple[int, ...], tuple[str, ...]]:
            omitted: tuple[int, ...] = {
                "interpreted": self.functions, "piece": self.firsts, "the rest": self.but_the_first}.get(tier, ())
            extra = ("--stack-census",) if tier == "census" else ()
            return omitted, extra

        controls = {}
        for tier in sorted({m[1] for m in ranges + drains}):
            shapes = tuple(m[5] for m in ranges + drains if m[1] == tier)
            controls[tier] = self._runs(*options(tier), {"recomp.c": boundary._OBSERVE_DRAIN}, shapes)

        def run(mutant: tuple[str, str, str, str, str, str, int]) -> dict[str, int]:
            _name, tier, source, old, new, shape, _wrong = mutant
            omitted, extra = options(tier)
            changes = {source: (old, new)}
            if mutant not in returns:
                changes["recomp.c"] = boundary._OBSERVE_DRAIN
            return self._runs(omitted, extra, changes, (shape,))[shape, 0]

        with ThreadPoolExecutor(max_workers=os.cpu_count()) as pool:
            found = list(pool.map(run, mutants))
        for mutant, registers in zip(mutants, found, strict=True):
            name, tier, _, _, _, shape, wrong = mutant
            with self.subTest(name, shape=shape):
                v0, moved = self.shapes[shape].ends[0]
                self.assertNotEqual(moved, wrong)
                self.assertEqual(registers["r2"], v0)
                if mutant in ranges:
                    self.assertEqual(controls[tier][shape, 0]["split"], 1)
                    self.assertEqual(registers["split"], 0)
                    self.assertEqual(registers["r3"], _PROBE_SP + moved)
                else:
                    if mutant in drains:
                        self.assertEqual(controls[tier][shape, 0]["drain"], _PROBE_SP + moved)
                    self.assertEqual(registers["drain" if mutant in drains else "r3"], _PROBE_SP + wrong)


if __name__ == "__main__":
    unittest.main()
