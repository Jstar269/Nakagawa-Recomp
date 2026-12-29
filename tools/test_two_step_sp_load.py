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

import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time
import types
import unittest
import unittest.mock
from collections.abc import Callable, Sequence
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import NamedTuple

try:
    from tools import scratch_dir
    from tools import test_dispatch_call_boundary as boundary
    from tools.test_codegen_runtime_modules import ladder
except ModuleNotFoundError:
    import scratch_dir  # type: ignore[no-redef]
    import test_dispatch_call_boundary as boundary  # type: ignore[no-redef]
    from test_codegen_runtime_modules import ladder  # type: ignore[no-redef]


ROOT = Path(__file__).resolve().parent.parent
CODEGEN = ROOT / "tools" / "codegen.py"
sys.path.insert(0, str(ROOT / "tools"))   # codegen.py imports its siblings by their plain names

import codegen  # noqa: E402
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
             text_words: int | None = None) -> tuple[int, str, dict[str, int]]:
        """A run's exit status, its output and what it printed of the registers."""
        with scratch_dir.TemporaryDirectory(prefix="rare_shape_") as tmp:
            exe, output = boundary._build_depth_probe(
                words, Path(tmp), codegen_args=codegen_args, text_words=text_words)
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

    def test_a_guest_module_that_runs_off_its_named_sections_stops_as_a_jump_there_does(self) -> None:
        # A build owns only the named code of a guest module, so a `j` out of it stops by name.
        base = 0x2000
        load, leave = boundary._addiu(_V0, 0, 0x20), (boundary._addiu(_V0, _V0, 0x3A), boundary._jr(_RA), _NOP)
        caller = boundary._probe_program([boundary._ori(_T9, 0, base), boundary._jr(_T9), _NOP])
        for way, named in (("j", (load, boundary._j(base + 0xC), _NOP)), ("word", (load, _NOP)),
                           ("branch", (load, boundary._i(0x05, 4, 0, -2), _NOP))):
            with self.subTest(way), scratch_dir.TemporaryDirectory(prefix="rare_shape_module_") as tmp:
                module = Path(tmp) / "module.elf"
                boundary._write_minimal_elf(module, (*named, *leave), base=base, exported_entries=(base,),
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


def _word(item: Item) -> int:
    assert isinstance(item, int), "a label or a transfer to one has no word of its own"
    return item & 0xFFFFFFFF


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
    it: v0 = 0x5A at the caller's $sp. P leaves for another stack and comes back. It hands on by a
    jump table too, which the build does not follow, so Q is not told of it (handed_sp_state in
    tools/codegen.py) and P's record alone keeps F's restore."""
    save, load = boundary._sw(_SP, 0x14, _S1), boundary._lw(_SP, 0x14, _S1)
    away = [_jal("G"), _NOP]

    def piece(head: list[Item], *body: Item) -> Shape:
        return Shape([*_FRAME, *head, *_to("P"), "P", *body, *_to("Q"),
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
    # U is not told of the other stack, as Q of _piece_shapes is not.
    hand_on = [_j("T"), _NOP, "T", boundary._lw(_RA, 0x1C, _S1), boundary._addiu(_SP, _SP, -0x20),
               boundary._sw(_RA, 0x1C, _SP), *_to("U"), "U", *_epilogue(0x20, 0x3B)]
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


def _stack_shapes() -> dict[str, Shape]:
    shapes = {f"back from {'below' if offset < 0 else 'above'}, {name}": shape
              for offset in (_BELOW, _ABOVE) for name, shape in _there_and_back_shapes(offset).items()}
    return {**shapes, **_piece_shapes(), **_frame_shapes(), **_held_code_shapes()}


def _image_of(shapes: dict[str, Shape], base: int = boundary._PROBE_BASE
              ) -> tuple[tuple[int, ...], tuple[int, ...], tuple[int, ...], tuple[int, ...]]:
    """One image with every shape, from ``base``: the words, and the address of each F, of the first
    of each shape's other entries, and of all of those.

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
        firsts += [local(number, label) for label in shape.entries[:1]]
        others += [local(number, label) for label in shape.entries]
    items += [word for label in others for word in (_jal(label), _NOP)]      # each is an entry
    labels: dict[str, int] = {}
    at = base
    for item in items:
        if isinstance(item, str):
            labels[item] = at
        else:
            at += 4
    words: list[int] = []
    for item in items:
        if isinstance(item, tuple):
            words.append(item[0](base + 4 * len(words), labels[item[1]]))
        elif isinstance(item, int):
            words.append(item)
    return (tuple(words), tuple(labels[f"F {number}"] for number in range(count)),
            tuple(labels[label] for label in firsts), tuple(labels[label] for label in others))


class _ShapeRuns(unittest.TestCase):
    """Runs of one image that holds every shape of a class (_image_of)."""

    shapes: dict[str, Shape]
    words: tuple[int, ...]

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
        return results


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the generated depth probe")
class StackShapeTests(_ShapeRuns):
    """Each shape of _stack_shapes, translated and in the interpreter.

    With every F and every other entry in the interpreter nothing but the guest's own
    instructions sets $sp, so that run is what a PSP does. What it ends with is also what the
    calling convention says: a function gives $sp back as it got it, unless it left for another
    stack for good. Every mix of translated and interpreted bodies has to end like it.
    """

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
                 ("nothing, census", (), ("--stack-census",)))
        with ThreadPoolExecutor(max_workers=os.cpu_count()) as pool:
            runs = list(pool.map(lambda tier: self._runs(*tier[1:]), tiers))
        for (tier, omitted, extra), run in zip(tiers, runs, strict=True):
            for (name, a0), found in run.items():
                shape = self.shapes[name]
                if extra and not shape.census:
                    continue
                with self.subTest(name, a0=a0, interpreted=tier):
                    interpreted = found.pop("interp")
                    if not omitted and not shape.resumed:
                        self.assertEqual(interpreted, 0)
                    self.assertEqual(found, expected[name, a0])

    def test_each_part_of_the_rule_decides_a_shape(self) -> None:
        """Each mutant breaks one part, and a shape then ends at another $sp than its own, the
        one the broken part gives. "generated" runs every body translated, "census" under the
        stack census, "interpreted" each F in the interpreter, "piece" the first piece of each and
        "the rest" all but that piece; recomp.h's rule is mutated for generated code alone, since
        the interpreter's own copy of the header is not."""
        kept = "if ((from < after ? from : after) <= entry && (from < after ? after : from) >= *left) {"
        copied = "return named == SR_TAIL_RELEASES_ALL || sp >= entry;"
        mutants = (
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
             'above = f"if (s->r[29] > {_frame_top(chain)}) _sp_left = _sp_load;"', 'above = ";"',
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
             "    if (sets && write != SR_SP_WRITE_REPLACE && (from >= before || from >= own_sp) &&\n"
             "        after < before && after < own_sp) return;\n", "",
             "a loaded word lowered in the frame", -0x40),
            ("an interpreted move above the entry leaves no trace", "interpreted", "guest_interp.c",
             "        if (sets && after > *frame_sp) *left_sp = before;\n", "",
             "up through an argument, back by a load", -0x20),
            ("an interpreted load down to the entry $sp voids every restore", "piece", "guest_interp.c",
             "const uint32_t bound = frame_sp == NULL || after < own_sp ?",
             "const uint32_t bound = frame_sp == NULL || after < before ?",
             "a piece that takes the frame it freed back", -0x20),
            ("an interpreted copy of $sp is a loaded word on the run's own stack", "piece", "guest_interp.c",
             "return loaded_sp && frame_sp != NULL && sr_sp_may_be_away(*frame_sp, s->r[29], release_sp);",
             "return loaded_sp;", "a piece that goes back to a copy it took after a free", -0x20),
            ("an interpreted loaded word above the entry points below the frame", "piece", "guest_interp.c",
             "(from >= before || from >= own_sp) &&", "from >= before &&",
             "a piece that lowers $sp from above its entry", -0x20),
            ("an interpreted return from the stack above says nothing", "the rest", "guest_interp.c",
             "                    note_step_return(tail_step, loaded_sp, release_sp);\n"
             "                    return SR_GUEST_INTERP_CALL_RETURN;\n",
             "                    return SR_GUEST_INTERP_CALL_RETURN;\n",
             "a second piece that returns on the stack above", 0),
        )

        def run(mutant: tuple[str, str, str, str, str, str, int]) -> dict[str, int]:
            _name, tier, source, old, new, shape, _wrong = mutant
            omitted = {"interpreted": self.functions, "piece": self.firsts,
                       "the rest": self.but_the_first}.get(tier, ())
            extra = ("--stack-census",) if tier == "census" else ()
            return self._runs(omitted, extra, {source: (old, new)}, (shape,))[shape, 0]

        with ThreadPoolExecutor(max_workers=os.cpu_count()) as pool:
            found = list(pool.map(run, mutants))
        for (name, _tier, _source, _old, _new, shape, wrong), registers in zip(mutants, found, strict=True):
            with self.subTest(name, shape=shape):
                v0, moved = self.shapes[shape].ends[0]
                self.assertNotEqual(moved, wrong)
                self.assertEqual((registers["r2"], registers["r3"]), (v0, _PROBE_SP + wrong))


# --- a chain of bodies judges $sp as one body would ----------------------------------------------

def _cut_shapes() -> dict[str, Shape]:
    """Code that goes to another stack through a register, cut into bodies of their own at every
    choice of three places by a `j`. "for good": load | move | call | return there, at $sp there.
    "and back": load | move, call | come back | pop, at the caller's $sp. The other stack lies below
    F's or above it, and the way back starts from a register or from memory."""
    shapes = {}
    for offset, where in ((_BELOW, "below"), (_ABOVE, "above")):
        load = [*_FRAME, boundary._sw(_SP, 0x14, _S1), boundary._addu(_S0, _SP, 0),
                boundary._addiu(_T8, _SP, offset), boundary._sw(_T8, 0x10, _S1),
                boundary._lw(_A1, 0x10, _S1)]
        move, call = [boundary._addu(_SP, _A1, 0)], [_jal("G"), _NOP]
        leaf = [boundary._lw(_RA, 0x1C, _S1), boundary._jr(_RA), boundary._addiu(_V0, _V0, 0x3A)]
        codes: dict[str, tuple[tuple[Sequence[Item], ...], int]] = {
            f"{where}, for good": ((load, move, call, leaf), offset - 0x20)}
        for back, by in ((boundary._addu(_SP, _S0, 0), "a register"), (boundary._lw(_SP, 0x14, _S1), "memory")):
            codes[f"{where} and back by {by}"] = ((load, [*move, *call], [back], _epilogue(0x20, 0x3A)), 0)
        for name, (parts, moved) in codes.items():
            for places in range(8):
                cuts = [place for place in (1, 2, 3) if places >> place - 1 & 1]
                code = list(parts[0])
                for place in (1, 2, 3):
                    code += [_j(f"L{place}"), _NOP, f"L{place}"] if place in cuts else []
                    code += parts[place]
                shapes[f"{name}, cut at {cuts}"] = Shape(
                    code, tuple(f"L{place}" for place in cuts), ((0x5A, moved),))
    return shapes


def _chain_shapes() -> dict[str, Shape]:
    """More chains whose bodies need to know what those before them did to $sp. Where the last piece
    frees F's frame it is reached through a register, which the build does not follow. That piece
    gives back the $sp it was entered at, and only what those before it recorded makes up for it."""
    load, move = boundary._lw(_A1, 0x10, _S1), boundary._addu(_SP, _A1, 0)
    save, back, call = boundary._addu(_S0, _SP, 0), boundary._addu(_SP, _S0, 0), [_jal("G"), _NOP]

    def other(offset: int, slot: int = 0x10) -> list[Item]:
        """The pointer of the stack ``offset`` from $sp, in F's frame."""
        return [boundary._addiu(_T8, _SP, offset), boundary._sw(_T8, slot, _S1)]

    def leaf(*slot: Item) -> list[Item]:
        """Back to the caller on the stack $sp is on, or gets to in the slot of the return."""
        return [boundary._lw(_RA, 0x1C, _S1), boundary._addiu(_V0, 0, 0x5A), boundary._jr(_RA),
                *(slot or (_NOP,))]

    def go(target: str) -> list[Item]: return [_j(target), _NOP]

    below, there = [*_FRAME, *other(_BELOW)], ((0x5A, _BELOW - 0x20),)
    stays = [boundary._addiu(_V0, 0, 0), *_epilogue(0x20, 0x5B)]
    shapes = {
        # The ways from the load to the move, besides the plain `j` of the cuts.
        "a load and a move in delay slots": Shape(
            [*below, _j("X"), load, "X", *leaf(move)], ("X",), there),
        "a move that F runs on into": Shape([*below, load, "X", move, *leaf()], ("X",), there),
        "a load held across a call": Shape(
            [*below, boundary._lw(_S0, 0x10, _S1), *call, "X", back, *leaf()], ("X",), there),
        "a loaded word that the body between copies": Shape(
            [*below, load, *go("Y"), "Y", boundary._addu(_A2, _A1, 0), *go("X"),
             "X", boundary._addu(_SP, _A2, 0), *leaf()], ("Y", "X"), there),
        "a branch to the move": Shape(
            [*below, load, _branch(0x04, _A0, 0, "X"), _NOP, *stays, "X", move, *leaf()],
            ("X",), (*there, (0x5B, 0))),
        "a likely branch with the load in its slot": Shape(
            [*below, _branch(0x14, _A0, 0, "X"), load, *stays, "X", move, *leaf()],
            ("X",), (*there, (0x5B, 0))),
        # Only the run tells whether X moves a loaded word, a switch, or F's own lowered $sp, an
        # alloca that U frees.
        "a move of a word that one of two ways loaded": Shape(
            [*below, _if_a0("ON"), _NOP, load, *go("X"), "ON", boundary._addiu(_A1, _SP, -0x40), *go("X"),
             "X", move, _if_a0("FREE"), _NOP, *go("T"), "FREE", *go("U"), "T", *leaf(),
             "U", boundary._addiu(_SP, _SP, 0x40), *stays], ("X", "T", "U"), (*there, (0x5B, 0))),
        # F goes there by `lw sp`, takes a copy of $sp and comes back. X goes there by that copy.
        "a copy of the other stack's $sp that the next body moves": Shape(
            [*below, save, boundary._lw(_SP, 0x10, _S1), *call, boundary._addu(_S2, _SP, 0), back,
             *go("X"), "X", boundary._addu(_SP, _S2, 0), *leaf()], ("X",), there),
        # X leaves F's frame for the first stack. Z goes on to the lowest and from there to the
        # highest, which is no way back to F's frame.
        "on through other stacks in the next body": Shape(
            [*below, *other(2 * _BELOW, 0x14), *other(_BELOW // 2, 0x18), load,
             boundary._lw(_A2, 0x14, _S1), boundary._lw(_S2, 0x18, _S1), *go("X"), "X", move, *go("Z"),
             "Z", boundary._addu(_SP, _A2, 0), boundary._addu(_SP, _S2, 0), *leaf()],
            ("X", "Z"), ((0x5A, _BELOW // 2 - 0x20),)),
        # X goes round once more: it leaves the first stack for one below that.
        "a body that moves a loaded word in every round": Shape(
            [*below, *other(2 * _BELOW, 0x14), boundary._addiu(_S2, 0, 1), load, *go("X"),
             "X", move, _branch(0x04, _S2, 0, "OUT"), boundary._addiu(_S2, _S2, -1),
             _j("X"), boundary._lw(_A1, 0x14, _S1), "OUT", *leaf()],
            ("X",), ((0x5A, 2 * _BELOW - 0x20),)),
        # On the other stack X calls V, which calls X with the address of an alloca that U frees. That
        # is no loaded word, though X was entered with one before.
        "a body that moves a loaded word and is called again": Shape(
            [*below, boundary._addiu(_S2, 0, 1), load, *go("X"),
             "X", _branch(0x04, _S2, 0, "AGAIN"), boundary._addiu(_S2, _S2, -1), move,
             _jal("V"), _NOP, *leaf(), "AGAIN", move, *go("U"),
             "V", boundary._addiu(_SP, _SP, -0x10), boundary._sw(_RA, 0xC, _SP),
             boundary._addiu(_A1, _SP, -0x40), _jal("X"), _NOP,
             boundary._lw(_RA, 0xC, _SP), boundary._jr(_RA), boundary._addiu(_SP, _SP, 0x10),
             "U", boundary._jr(_RA), boundary._addiu(_SP, _SP, 0x40)], ("X", "V", "U"), there),
    }
    # Y goes to another stack by `lw sp`, which the build does not follow to U and K. K loads the
    # pointers of one below that and of one between it and F's. X goes to the first, and Z on to the
    # second: no way back to F's. The census wraps U, which writes no $sp and is told of nothing.
    for name, jump in (("a jump", go("Y")), ("a register jump", _to("Y")), ("F's own load of $sp", [])):
        shapes[f"on to a stack in between, after {name}"] = Shape(
            [*_FRAME, *other(2 * _BELOW), *other(4 * _BELOW, 0x14), *other(_BELOW, 0x18), *jump,
             *(["Y"] if jump else []), boundary._lw(_SP, 0x10, _S1), *go("U"), "U", *go("K"),
             "K", boundary._lw(_A1, 0x14, _S1), boundary._lw(_S2, 0x18, _S1), *go("X"),
             "X", move, *call, *go("Z"), "Z", boundary._addu(_SP, _S2, 0), *go("T"), "T", *leaf()],
            ("X", *(["Y"] if jump else []), "U", "K", "Z", "T"), there, census=False)
    # F pushes two arguments and Y frees one of them by a loaded word: that lands in the chain's frame,
    # above Y's entry $sp. So the copy that Y takes there is no other stack's, and what it lowers $sp
    # by with it is an alloca, which P frees.
    shapes["a piece that frees part of the frame by a loaded word"] = Shape(
        [*_FRAME, boundary._sw(_SP, 0x14, _S1), boundary._lw(_A2, 0x14, _S1),
         boundary._addiu(_SP, _SP, -0x10), *go("Y"), "Y", boundary._addiu(_SP, _A2, -8),
         boundary._addiu(_S2, _SP, -0x40), boundary._addu(_SP, _S2, 0), *call, *_to("P"),
         "P", boundary._addu(_SP, _S1, 0), *_epilogue(0x20, 0x3A)], ("Y", "P"), ((0x5A, 0),))
    for offset, where in ((_BELOW, "below"), (_ABOVE, "above")):
        away, pop = [*_FRAME, save, *other(offset)], _epilogue(0x20, 0x3A)
        # F goes there itself, and X comes back.
        shapes[f"{where}, back in the body after the one that left"] = Shape(
            [*away, load, move, *call, *go("X"), "X", back, *_to("P"), "P", *pop], ("X", "P"), ((0x5A, 0),))
        # With a0 = 0 Y stays there for good, and with a0 = 1 it comes back. X went there, or F did.
        for name, start in (("", [load, *go("X"), "X", move]), (" that F left", [load, move, *go("X"), "X"])):
            shapes[f"{where}, back on one of two ways{name}"] = Shape(
                [*away, *start, *call, *go("Y"), "Y", _if_a0("BACK"), _NOP, *go("T"),
                 "BACK", back, *_epilogue(0x20, 0x3B), "T", *leaf()], ("X", "Y", "T"),
                ((0x5A, offset - 0x20), (0x5B, 0)))
        # Only the chain around X knows the end of its frame where Y, which loads the word, starts a
        # chain of its own: after a register jump, or below F interpreted.
        for name, jump in (("a jump", go("Y")), ("a register jump", _to("Y"))):
            # X comes back to exactly F's entry $sp and makes another frame, which P frees.
            shapes[f"{where}, back to the entry $sp, loaded after {name}"] = Shape(
                [save, *_FRAME, *other(offset), *jump, "Y", load, *go("X"), "X", move, *call, back,
                 boundary._addiu(_SP, _SP, -0x20), *_to("P"), "P", *pop], ("Y", "X", "P"), ((0x5A, 0),))
            # The frame goes on above X's entry $sp, or Y's, which leaves it itself or leaves that to X.
            start = [*away, boundary._addiu(_SP, _SP, -0x10), *jump, "Y", load]
            shapes[f"{where}, back above the entry $sp, loaded after {name}"] = Shape(
                [*start, *go("X"), "X", move, *call, back, *_to("P"), "P", *pop],
                ("Y", "X", "P"), ((0x5A, 0),))
            shapes[f"{where}, back above the entry $sp, left after {name}"] = Shape(
                [*start, move, *call, *go("X"), "X", back, *_to("P"), "P", *pop],
                ("Y", "X", "P"), ((0x5A, 0),))
        # P goes on in F's frame with one of its own, and N frees both and hands on to M, a function
        # of its own that starts above P. M goes to the other stack, Z comes back, and T frees M's frame.
        shapes[f"{where}, back in a function that starts above the piece before it"] = Shape(
            [*_FRAME, *_to("P"), "P", boundary._addiu(_SP, _SP, -0x10), *go("N"),
             "N", boundary._lw(_RA, 0x2C, _SP), boundary._addiu(_SP, _SP, 0x30), *go("M"),
             "M", boundary._addiu(_SP, _SP, -0x10), boundary._sw(_RA, 0xC, _SP), boundary._ori(_S1, _SP, 0),
             save, *other(offset, 0), boundary._lw(_A1, 0, _S1), move, *call, *go("Z"),
             "Z", back, *_to("T"), "T", *_epilogue(0x10, 0x3A)], ("P", "N", "M", "Z", "T"), ((0x5A, 0),))
        # P frees the frame it was handed and takes it back by a load, before or after a trip: that
        # goes down, but not below the $sp it was entered at, so F's restore stands.
        again = [boundary._addiu(_SP, _SP, 0x20), boundary._lw(_SP, 0x14, _S1)]
        trip = [move, *call, back]
        for name, body in (("before", [*again, *trip]), ("after", [*trip, *again])):
            shapes[f"{where}, a piece that takes the frame it freed back {name} a trip"] = Shape(
                [*away, boundary._sw(_SP, 0x14, _S1), load, *go("X"), "X", *body, *_to("P"), "P", *pop],
                ("X", "P"), ((0x5A, 0),))
        # A frame that one body makes on the other stack is the next one's to free: X's, where X went
        # there, or Y's.
        push, free = boundary._addiu(_SP, _SP, -0x10), boundary._addiu(_SP, _SP, 0x10)
        for name, body in (("the body that went", ["X", move, push, *call]),
                           ("a body", ["X", move, *go("Y"), "Y", push, *call])):
            shapes[f"{where}, a frame there that {name} makes and the next one frees"] = Shape(
                [*away, load, *go("X"), *body, *go("Z"), "Z", free, *leaf()],
                tuple(label for label in ("X", "Y", "Z") if label in (*body, "Z")),
                ((0x5A, offset - 0x20),))
        # MIPS32 Volume II (ADDIU, SUBU, JR). The return leaves the new frame allocated.
        for name, jump in (("a jump", go("Y")), ("a register jump", _to("Y"))):
            for op, adjust in (("addiu", [push]), ("subu", [boundary._addiu(_T0, 0, 0x10),
                                                            boundary._subu(_SP, _SP, _T0)])):
                shapes[f"{where}, {op} after {name}"] = Shape(
                    [*away, load, *go("X"), "X", move, *jump, "Y", *adjust, *call, *go("Z"), "Z", *leaf()],
                    ("X", "Y", "Z"), ((0x5A, offset - 0x30),))
        shapes[f"{where}, a push between register jumps"] = Shape(
            [*away, load, *go("X"), "X", move, *_to("Y"), "Y", push, *_to("Z"), "Z", *call, *leaf()],
            ("X", "Y", "Z"), ((0x5A, offset - 0x30),))
        # The bodies there make a frame on the other stack, and the last one leaves it behind.
        shapes[f"{where}, back past a frame there"] = Shape(
            [*away, load, *go("X"), "X", move, *go("Y"), "Y", boundary._addiu(_SP, _SP, -0x20), *call,
             *go("Z"), "Z", back, *_to("P"), "P", *pop], ("X", "Y", "Z", "P"), ((0x5A, 0),))
        # Y only takes a copy of $sp there. Z comes back, and P leaves for good by that copy.
        shapes[f"{where}, back and there again by a copy"] = Shape(
            [*away, load, *go("X"), "X", move, *go("Y"), "Y", boundary._addu(_S2, _SP, 0), *call, *go("Z"),
             "Z", back, *go("P"), "P", boundary._addu(_SP, _S2, 0), *leaf()], ("X", "Y", "Z", "P"),
            ((0x5A, offset - 0x20),))
        # Y does both: it was entered on the other stack, and that is no part of the frame it is back in.
        shapes[f"{where}, back and there again in one body"] = Shape(
            [*away, load, boundary._addu(_S2, _A1, 0), *go("X"), "X", move, *call, *go("Y"), "Y", back, *call,
             boundary._addu(_SP, _S2, 0), *go("T"), "T", *leaf()], ("X", "Y", "T"), ((0x5A, offset - 0x20),))
        # It comes back and leaves for good by a word that F loaded.
        shapes[f"{where}, back and there again"] = Shape(
            [*away, load, boundary._addu(_S2, _A1, 0), *go("X"), "X", move, *call, *go("Y"), "Y", back,
             *go("Z"), "Z", boundary._addu(_SP, _S2, 0), *leaf()], ("X", "Y", "Z"),
            ((0x5A, offset - 0x20),))
    return shapes


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the generated depth probe")
class ChainTests(_ShapeRuns):
    """The bodies that a jump joins judge $sp as one body would (handed_sp_state in tools/codegen.py,
    sr_tail_hand_on and sr_tail_take in src/rt/recomp.h). As for StackShapeTests, the run with every
    body in the interpreter is what a PSP does, and every tier has to end like it."""

    functions: tuple[int, ...]
    others: tuple[int, ...]
    #: The address of every shape's first other entry, of every second one, and so on.
    pieces: tuple[tuple[int, ...], ...]

    @classmethod
    def setUpClass(cls) -> None:
        cls.shapes = {**_cut_shapes(), **_chain_shapes()}
        cls.words, cls.functions, _firsts, cls.others = _image_of(cls.shapes)
        places = [place for shape in cls.shapes.values() for place, _label in enumerate(shape.entries)]
        cls.pieces = tuple(tuple(at for at, place in zip(cls.others[1:], places, strict=True) if place == wanted)
                           for wanted in range(max(places) + 1))

    def test_a_chain_ends_like_one_body_in_every_tier(self) -> None:
        expected = self._runs((*self.functions, *self.others))
        for (name, a0), found in expected.items():
            with self.subTest(name, a0=a0, interpreted="everything"):
                v0, moved = self.shapes[name].ends[a0]
                self.assertGreater(found.pop("interp"), 0)
                self.assertEqual((found["r2"], found["r3"]), (v0, _PROBE_SP + moved))
        tiers = {"nothing": ((), ()), "nothing, census": ((), ("--stack-census",)),
                 "nothing, split": ((), ("--region-split-threshold=0",)),
                 "nothing, promoted": ((), ("--promote-registers",)),
                 "F": (self.functions, ()), "F, census": (self.functions, ("--stack-census",)),
                 **{f"piece {place}": (at, ()) for place, at in enumerate(self.pieces)},
                 **{f"piece {place}, census": (at, ("--stack-census",))
                    for place, at in enumerate(self.pieces)}}
        with ThreadPoolExecutor(max_workers=os.cpu_count()) as pool:
            runs = list(pool.map(lambda tier: self._runs(*tier), tiers.values()))
        for (tier, (_omitted, extra)), run in zip(tiers.items(), runs, strict=True):
            for (name, a0), found in run.items():
                if "--stack-census" in extra and not self.shapes[name].census:
                    continue
                with self.subTest(name, a0=a0, interpreted=tier):
                    interpreted, want = found.pop("interp"), dict(expected[name, a0])
                    if tier.startswith("nothing"):
                        self.assertEqual(interpreted, 0)
                    if tier == "nothing, split":
                        # The entry body is split too, and then gives its $sp back only from below.
                        del found["r29"], want["r29"]
                    self.assertEqual(found, want)

    def test_each_part_of_a_chain_decides_a_shape(self) -> None:
        """Each mutant breaks one part, and a shape then ends at another $sp than its own, the one the
        broken part gives. "way" names the bodies left to the interpreter, and a build with the
        stack census or one that splits bodies at every entry. "thread" is a run in which another
        guest thread runs at every yield."""
        hand, tail = "{emit_hand_on(ctx.chain, target)}", "{emit_tail_transfer("
        known = "G(target), ADDRESS_SPACE.symbol(target, resume_owners), resumable or "
        saved = ("_CALL_SAVED_MARKS = _ELSEWHERE | _STILL_AWAY | "
                 "sum((1 | 1 << _EARLIER) << reg for reg in _CALL_SAVED_GPRS)")
        held, copied = "a load held across a call", "a copy of the other stack's $sp that the next body moves"
        cut, one_way = "below, for good, cut at [1]", "below, back on one of two ways"
        round_trip, past = "below, back in the body after the one that left", "below, back past a frame there"
        taken_back = "below, a piece that takes the frame it freed back after a trip"
        to_the_entry = "below, back to the entry $sp, loaded after a jump"
        again, between = "below, back and there again", "on to a stack in between, after "
        frees = "a piece that frees part of the frame by a loaded word"
        mutants = (
            # What the build finds.
            ("no chain is found", "", "codegen.py", "    if not moves:\n        return HandedSpState()\n",
             "    return HandedSpState()\n", cut, 0, 0),
            ("a copy of a loaded word is none", "", "codegen.py", "            elif held or w >> 26 == 0x23:\n",
             "            elif held and source == 29 or w >> 26 == 0x23:\n",
             "a loaded word that the body between copies", 0, 0),
            ("a copy of the other stack's $sp is no loaded word", "", "codegen.py",
             "held = marks & (_AWAY | _ELSEWHERE if source == 29 else 1 << source)",
             "held = marks & (0 if source == 29 else 1 << source)", copied, 0, 0),
            ("a `lw sp` leads to no other stack", "", "codegen.py",
             "            if _sets_sp(w) and not _moves_into_sp(w):\n                marks |= _ELSEWHERE\n"
             "            elif", "            if", copied, 0, 0),
            ("a call changes every register", "", "codegen.py", saved,
             "_CALL_SAVED_MARKS = _ELSEWHERE | _STILL_AWAY | _AWAY", held, 0, 0),
            ("a call brings the chain back", "", "codegen.py", saved,
             "_CALL_SAVED_MARKS = sum(1 << reg for reg in _CALL_SAVED_GPRS if reg != 29)", round_trip, 0, -0x20),
            ("no entry is told that the chain is away", "", "codegen.py",
             "and (reg != 29 or entry in judged)", "and reg != 29", one_way, 1, _BELOW - 0x20),
            ("an entry that frees stack is not told that the chain is away", "", "codegen.py",
             "_makes_stack(w) < 0", "False",
             "below, a frame there that the body that went makes and the next one frees", 0, _BELOW - 0x30),
            ("a piece that makes a frame is not told", "", "codegen.py",
             "_makes_stack(w) > 0", "False",
             "below, addiu after a jump", 0, _BELOW - 0x20),
            ("a piece that subtracts a register is not told", "", "codegen.py",
             " or adjusts_by_register(w))", ")", "above, subu after a jump", 0, _ABOVE - 0x20),
            ("a register jump misses a piece that leaves a frame", "", "codegen.py",
             "way.returns or way.anywhere and not owns", "way.anywhere and not owns",
             "above, addiu after a register jump", 0, _ABOVE - 0x20),
            ("a push between register jumps loses its stack", "", "codegen.py",
             "way.returns or way.anywhere and not owns", "way.returns",
             "below, a push between register jumps", 0, _BELOW - 0x20),
            ("only the body that comes back is told", "", "codegen.py",
             "pending += [at for at in leading_to(addr) if marks.get(at, 0) & _AWAY",
             "pending += [at for at in leading_to(addr) if addr not in entries and marks.get(at, 0) & _AWAY",
             past, 0, -0x20),
            ("a delay slot runs on to the word after it", "", "codegen.py",
             "            if slot:\n                yield addr - 4\n            if not slot or", "            if",
             "a load and a move in delay slots", 0, 0),
            ("a branch leads to no other body", "split", "codegen.py",
             "        transfers.setdefault(target, []).extend(source for source, _kind in sources)\n",
             "        pass\n", "a branch to the move", 0, 0),
            # Each transfer hands on, to a body and to an address that has none.
            ("a j hands nothing on", "", "codegen.py", f"{hand}{tail}{known}addr", f"{tail}{known}addr",
             cut, 0, 0),
            ("a j to an address hands nothing on", "L1", "codegen.py",
             f"{hand}{tail}'_t', None, resumable or addr", f"{tail}'_t', None, resumable or addr", cut, 0, 0),
            ("a branch hands nothing on", "split", "codegen.py",
             "tail = emit_hand_on(ctx.chain, target) + emit_tail_transfer(", "tail = emit_tail_transfer(",
             "a branch to the move", 0, 0),
            ("a branch to an address hands nothing on", "split, X", "codegen.py",
             f"      if (_c) {{{{ {{{{ s->pc = {{G(target)}}; {hand}",
             "      if (_c) {{ {{ s->pc = {G(target)}; ", "a branch to the move", 0, 0),
            ("a likely branch to an address hands nothing on", "split, X", "codegen.py",
             f"{{_delay_inline}} {{{{ s->pc = {{G(target)}}; {hand}",
             "{_delay_inline} {{ s->pc = {G(target)}; ", "a likely branch with the load in its slot", 0, 0),
            ("running on hands nothing on", "", "codegen.py", f"{hand}{tail}{known}guest",
             f"{tail}{known}guest", held, 0, 0),
            ("running on to an address hands nothing on", "X", "codegen.py",
             f'{hand}"\n                f"', '"\n                f"', held, 0, 0),
            ("running on leads to no other body", "", "codegen.py",
             "targets.union(edges.continuations.values())", "targets", held, 0, 0),
            # What a body of a chain hands on, and what it starts from.
            ("no register is handed on", "", "codegen.py", "f'_sp_loaded & 0x{mask:x}u' if mask else '0u'",
             "'0u'", cut, 0, 0),
            ("nobody hears where the frame was left", "", "codegen.py", "}, _sp_left, _sp_frame); \"",
             "}, 0u, _sp_frame); \"", past, 0, -0x20),
            ("a piece hands on its own entry $sp as the frame's", "", "codegen.py",
             "}, _sp_left, _sp_frame); \"", "}, _sp_left, _sp_entry); \"", past, 0, -0x20),
            ("the frame of a piece ends at its entry $sp", "", "codegen.py",
             'return "_sp_entry" if chain is None else "_sp_frame"', 'return "_sp_entry"', frees, 0, -0x68),
            ("a piece comes back only below its entry $sp", "", "codegen.py",
             "if (!sr_sp_set_away({_frame_top(chain)},", "if (!sr_sp_set_away(_sp_entry,", to_the_entry, 0, -0x20),
            ("a piece that takes its frame back leaves it", "", "codegen.py",
             '        below = f"({below} && s->r[29] < _sp_entry)"\n', "        pass\n", taken_back, 0, -0x20),
            ("a body takes what is handed on after its yield", "thread", "codegen.py",
             "    if chain is not None:   # before the yield",
             '    if chain is not None: out.append(f"    SR_YIELD(s, {G(start)});")\n'
             "    if chain is not None:   # before the yield", cut, 0, 0),
            ("the walk decides for a body of a chain, census", "census", "codegen.py",
             "bool(notes.mixed) or chain is not None\n", "bool(notes.mixed)\n", again, 0, -0x20),
            ("a body of a chain starts in the frame", "", "codegen.py",
             "**({_STAYED: 0, _HOME: 0} if exact else {})} if chain is None else {}\n",
             "**({_STAYED: 0, _HOME: 0} if exact else {})}\n", cut, 0, 0),
            ("no register is entered with a loaded word", "", "codegen.py",
             "for reg in notes.sources - (chain.taken if chain else frozenset())", "for reg in notes.sources",
             cut, 0, 0),
            ("a copy of $sp taken away from the frame is no loaded word", "", "codegen.py",
             "    if (notes.again or notes.chain is not None) and addr in notes.copies:\n",
             "    if notes.again and addr in notes.copies:\n", "below, back and there again by a copy", 0, 0),
            ("only the walk's own bodies keep marks", "", "codegen.py",
             "return bool(self.mixed or self.chain is not None and self.sources)", "return bool(self.mixed)",
             cut, 0, 0),
            ("a body keeps no mark that only a later one needs", "", "codegen.py",
             "        sources |= chain.handed_registers\n", "        pass\n", cut, 0, 0),
            ("a body that writes no $sp owes its entry $sp", "", "codegen.py",
             "    if not (explicit_sp_write or chain is not None\n", "    if not (explicit_sp_write\n", cut, 0, 0),
            # What the runtime makes of it (sr_tail_take and the dispatcher).
            ("a body does not learn how far up the frame goes", "", "recomp.h",
             "if (handed.left_sp != 0u || handed.frame_sp > *entry) *frame", "if (handed.left_sp != 0u) *frame",
             past, 0, -0x20),
            ("a piece judges by the chain's entry $sp", "", "recomp.h",
             "    if (handed.left_sp != 0u) {\n        *left",
             "    *entry = *named = *frame;\n    if (handed.left_sp != 0u) {\n        *left", taken_back, 0, -0x20),
            ("a body entered away takes itself for in the frame", "", "recomp.h",
             "        *left = handed.left_sp;\n", "        (void)left;\n", round_trip, 0, -0x20),
            ("a body entered away judges by its own entry $sp", "", "recomp.h",
             "        *entry = *named = *frame;\n", "        *named = *frame;\n",
             "below, back and there again in one body", 0, 0),
            ("a body entered away owes a restore", "", "recomp.h",
             "        if (handed.release_sp != 0u) {\n            *verdict", "        if (0) {\n            *verdict",
             one_way, 0, 0),
            ("a body entered away releases the frame alone", "", "recomp.h",
             "            *named = handed.release_sp;\n", "", "below, back and there again by a copy", 0, 0),
            ("the yield before a body loses it", "L1, thread", "recomp.c",
             "    handed.target = target;\n    sr_tail_handed = handed;\n",
             "    sr_tail_handed.target = target;\n", cut, 0, 0),
            ("a chain inside another knows only its own frame", "", "recomp.c",
             "handed.left_sp != 0u ? 0u : handed.frame_sp);", "0u);",
             "below, back to the entry $sp, loaded after a register jump", 0, -0x20),
            ("a chain inside another is told of a frame that was left", "F", "recomp.c",
             "handed.left_sp != 0u ? 0u : handed.frame_sp);", "handed.frame_sp);",
             f"{between}F's own load of $sp", 0, 0),
            # The drain.
            ("the drain drops the marks", "", "guest_interp.c", "{ next.target, next.loaded, next.left_sp,",
             "{ next.target, 0u, next.left_sp,", cut, 0, 0),
            ("the drain drops where the frame was left", "", "guest_interp.c",
             "{ next.target, next.loaded, next.left_sp,", "{ next.target, next.loaded, 0u,", round_trip, 0, -0x20),
            ("the drain drops the release", "", "guest_interp.c",
             "            next.left_sp != 0u ? next.release_sp : 0u,\n", "            0u,\n", one_way, 0, 0),
            ("the drain knows no frame", "", "guest_interp.c", ": chain.restores ? chain.restore_sp : 0u };",
             ": 0u };", past, 0, -0x20),
            ("a restore hides the frame around the chain", "F", "guest_interp.c",
             "chain.frame_sp != 0u ? chain.frame_sp\n                : chain.restores", "chain.restores",
             to_the_entry, 0, -0x20),
            ("a chain keeps the frame that it left", "", "guest_interp.c",
             "    if (bound >= chain->frame_sp) chain->frame_sp = 0u;\n", "", f"{between}a register jump", 0, 0),
            # The interpreter, as a step of a chain and as a caller that goes on in translated code.
            ("a step takes no marks", "L1", "guest_interp.c", "    loaded_words.mask = sr_tail_take(",
             "    loaded_words.mask = 0u; (void)sr_tail_take(", cut, 0, 0),
            ("a step does not know the values of the words", "X", "guest_interp.c",
             "loaded_words.value[r] = s->r[r];\n    int", "loaded_words.value[r] = 0u;\n    int", again, 0, 0),
            ("a step starts with no release", "Y", "guest_interp.c",
             "    int loaded_sp = verdict == SR_TAIL_RELEASES;\n", "    int loaded_sp = 0;\n", one_way, 0, 0),
            ("a step comes back only below its entry $sp", "X", "guest_interp.c",
             "sr_sp_set_away(*frame_sp,", "sr_sp_set_away(own_sp,", to_the_entry, 0, -0x20),
            ("the frame of a step ends at its entry $sp", "Y", "guest_interp.c",
             "(loaded_words.mask | left_sp) != 0u ? chain_frame_sp : tail_entry_sp;", "tail_entry_sp;",
             frees, 0, -0x68),
            ("a step that takes its frame back leaves it", "X", "guest_interp.c",
             "    const uint32_t own_sp = boundary != NULL ? boundary->entry_sp : tail_entry_sp;\n",
             "    const uint32_t own_sp = frame_sp != NULL ? *frame_sp : 0u;\n", taken_back, 0, -0x20),
            ("a step hands on no marks", "X", "guest_interp.c", "sr_tail_hand_on(loaded_words.mask, left_sp,",
             "sr_tail_hand_on(0u, left_sp,", again, 0, 0),
            ("a step does not say where it left", "X", "guest_interp.c",
             "sr_tail_hand_on(loaded_words.mask, left_sp,", "sr_tail_hand_on(loaded_words.mask, 0u,", past, 0, -0x20),
            ("a step hands on its own entry $sp as the frame's", "X", "guest_interp.c",
             "sr_tail_hand_on(loaded_words.mask, left_sp, chain_frame_sp);",
             "sr_tail_hand_on(loaded_words.mask, left_sp, tail_entry_sp);", past, 0, -0x20),
            ("a step's record says no release, census", "census, X", "guest_interp.c",
             "loaded_sp ? release_sp : tail_entry_sp,\n                               loaded_sp ? SR_TAIL_RELEASES\n"
             "                                         : tail_entry_sp",
             "tail_entry_sp,\n                               tail_entry_sp", one_way, 0, 0),
            ("a step that is back owes no restore, census", "census, Z", "guest_interp.c",
             ": tail_entry_sp != run_sp ? SR_TAIL_OWES : 0u);", ": 0u);", past, 0, -0x20),
            ("a step returns without its release, census", "census, L1", "guest_interp.c",
             "    if (tail_step && loaded_sp) sr_tail_note_exit(SR_TAIL_RELEASES, release_sp);\n",
             "#if !defined(SR_STACK_CENSUS_ENABLED)\n"
             "    if (tail_step && loaded_sp) sr_tail_note_exit(SR_TAIL_RELEASES, release_sp);\n#else\n"
             "    (void)tail_step; (void)loaded_sp; (void)release_sp;\n#endif\n", cut, 0, 0),
            ("an interpreted caller hands on no marks", "F", "guest_interp.c",
             "{ pc, loaded_words.mask, left_sp, loaded_sp ?", "{ pc, 0u, left_sp, loaded_sp ?", cut, 0, 0),
            ("an interpreted caller does not say where it left", "F", "guest_interp.c",
             "{ pc, loaded_words.mask, left_sp, loaded_sp ?", "{ pc, loaded_words.mask, 0u, loaded_sp ?",
             round_trip, 0, -0x20),
            ("an interpreted caller hands on no release", "F", "guest_interp.c",
             "left_sp, loaded_sp ? release_sp : 0u,\n", "left_sp, 0u,\n", f"{one_way} that F left", 0, 0),
            ("an interpreted caller hands on no frame", "F", "guest_interp.c",
             "left_sp != 0u ? boundary->entry_sp : entry_sp };", "left_sp != 0u ? boundary->entry_sp : 0u };",
             to_the_entry, 0, -0x20),
            ("an interpreted caller names no frame it left", "F", "guest_interp.c",
             "left_sp != 0u ? boundary->entry_sp : entry_sp };", "entry_sp };", round_trip, 0, -0x20),
        )

        def run(mutant: tuple[str, str, str, str, str, str, int, int]) -> tuple[int, int]:
            _name, way, source, old, new, shape, a0, _wrong = mutant
            words = way.split(", ") if way else []
            builds = {"census": "--stack-census", "split": "--region-split-threshold=0"}
            return self._ends(self.shapes[shape], tuple(builds[word] for word in words if word in builds),
                              a0=a0, mode=("other-thread",) if "thread" in words else (),
                              interpreted=tuple(word for word in words if word not in (*builds, "thread")),
                              mutate={source: (old, new)})

        with ThreadPoolExecutor(max_workers=os.cpu_count()) as pool:
            found = list(pool.map(run, mutants))
        for (name, way, _source, _old, _new, shape, a0, wrong), ends in zip(mutants, found, strict=True):
            with self.subTest(name, way=way, shape=shape):
                v0, moved = self.shapes[shape].ends[a0]
                self.assertNotEqual(moved, wrong)
                self.assertEqual(ends, (v0, wrong), "MUTANT_SURVIVED" if ends == (v0, moved) else "")

    def test_a_chain_that_is_away_goes_on_through_a_register(self) -> None:
        # The build does not see where such a jump leads, so it tells every piece of a function: one
        # that moves a register into $sp which it did not set, and one that frees stack which it did
        # not make. With a load and a move in two bodies the base saw no way to another stack, and
        # so it had the trips to a stack below right.
        away = [boundary._addu(_S0, _SP, 0), boundary._sw(_T8, 0x10, _S1), boundary._lw(_A1, 0x10, _S1)]
        move, back = boundary._addu(_SP, _A1, 0), boundary._addu(_SP, _S0, 0)
        call, leaf = [_jal("G"), _NOP], [boundary._lw(_RA, 0x1C, _S1), boundary._addiu(_V0, 0, 0x5A),
                                         boundary._jr(_RA), _NOP]
        jalr = [*_to("Y")[:1], _T9 << 21 | 0x09, _NOP]      # jalr $zero, t9
        shapes: dict[str, tuple[list[Item], tuple[str, ...], int]] = {
            "comes back": ([move, *call, *_to("Y"), "Y", back, *call, *_to("P"), "P", *_epilogue(0x20, 0x3A)],
                           ("X", "Y", "P"), 0),
            "comes back by jalr and returns": ([move, *call, *jalr, "Y", back, *_epilogue(0x20, 0x3A)],
                                               ("X", "Y"), 0),
            "hands on a frame there": ([boundary._addiu(_SP, _A1, -0x10), *_to("Y"),
                                        "Y", *call, boundary._addiu(_SP, _SP, 0x10), *leaf], ("X", "Y"), 1),
            "stays": ([move, *_to("Y"), "Y", *call, *leaf], ("X", "Y"), 1),
        }
        jobs = [(name, offset, way) for name, (_code, entries, _moved) in shapes.items()
                for offset in (_BELOW, _ABOVE)
                for way in ((), ("--stack-census",), ("F",), *((entry,) for entry in entries), ("F", *entries))]

        def ends(name: str, offset: int, way: tuple[str, ...],
                 mutate: dict[str, tuple[str, str]] | None = None) -> tuple[int, int]:
            code, entries, _moved = shapes[name]
            shape = Shape([*_FRAME, boundary._addiu(_T8, _SP, offset), *away, _j("X"), _NOP, "X", *code],
                          entries, ((0, 0),))
            return self._ends(shape, tuple(word for word in way if word.startswith("--")), mutate=mutate,
                              interpreted=tuple(word for word in way if not word.startswith("--")))

        mutants = (
            ("a register jump hands nothing on", "comes back", _ABOVE, _ABOVE - 0x20,
             "    if chain is None or target not in chain.hands:\n",
             "    if chain is None or target is None or target not in chain.hands:\n"),
            ("no piece is told", "comes back by jalr and returns", _ABOVE, _ABOVE - 0x20,
             "pieces() if way.anywhere and arrive & _STILL_AWAY else ())", "())"),
            ("a piece that frees stack is not told", "hands on a frame there", _BELOW, _BELOW - 0x30,
             " or unbalanced(entry))]", ")]"),
            ("a chain that leaves through a register is not away", "comes back", _BELOW, -0x20,
             "marks |= 1 << target | (0 if not earlier else _STILL_AWAY if target == 29 else",
             "marks |= 1 << target | (0 if not earlier else 0 if target == 29 else"),
        )
        with ThreadPoolExecutor(max_workers=os.cpu_count()) as pool:
            found = list(pool.map(lambda job: ends(*job), jobs))
            broken = list(pool.map(lambda mutant: ends(mutant[1], mutant[2], (), {
                "codegen.py": (mutant[4], mutant[5])}), mutants))
        for (name, offset, way), result in zip(jobs, found, strict=True):
            with self.subTest(name, offset=offset, way=way):
                self.assertEqual(result, (0x5A, (offset - 0x20) * shapes[name][2]))
        for (name, shape_name, _offset, wrong, _old, _new), result in zip(mutants, broken, strict=True):
            with self.subTest(name, shape=shape_name):
                self.assertEqual(result, (0x5A, wrong))

    def test_a_jump_before_shared_code_hands_on(self) -> None:
        # F and W branch to the same return. Only F hands on from its first run.
        shape = Shape(
            [*_FRAME, boundary._addiu(_T8, _SP, _BELOW), boundary._sw(_T8, 0x10, _S1),
             _if_a0("R"), _NOP, boundary._lw(_A1, 0x10, _S1), _j("X"), _NOP,
             "W", _branch(0x04, 0, 0, "R"), _NOP, "X", boundary._addu(_SP, _A1, 0),
             boundary._lw(_RA, 0x1C, _S1), boundary._addiu(_V0, 0, 0x5A), boundary._jr(_RA), _NOP,
             "R", *_epilogue(0x20, 0x5B)], ("W", "X"), ((0x5A, _BELOW - 0x20),))
        self.assertEqual(self._ends(shape), shape.ends[0])
        self.assertEqual(self._ends(shape, mutate={"codegen.py": (
            "region.leaves_for.union(leaves_for(insns.head))", "region.leaves_for")}), (0x5A, 0))

    def test_a_body_in_a_chain_walks_a_frame_of_its_own(self) -> None:
        # W and X lead to the same code at R, which is no entry, and entries that share code share
        # one walk of its frame. X alone is entered with a loaded word, and W is walked first. The
        # stack census builds no image in which two bodies hold the same code.
        shape = Shape(
            [*_FRAME, boundary._addiu(_T8, _SP, _BELOW), boundary._sw(_T8, 0x10, _S1),
             _if_a0("ON"), _NOP, boundary._lw(_A1, 0x10, _S1), _j("X"), _NOP,
             "ON", boundary._addu(_A1, _SP, 0), _j("W"), _NOP,
             "W", _branch(0x04, 0, 0, "R"), _NOP, "X", _branch(0x04, 0, 0, "R"), _NOP,
             boundary._jr(_RA), _NOP, "R", boundary._addu(_SP, _A1, 0),
             boundary._lw(_RA, 0x1C, _S1), boundary._addiu(_V0, 0, 0x5A), boundary._jr(_RA), _NOP],
            ("W", "X"), ((0x5A, _BELOW - 0x20),))
        for interpreted in ((), ("F",), ("W",), ("X",), ("F", "W", "X")):
            with self.subTest(interpreted=interpreted):
                self.assertEqual(self._ends(shape, interpreted=interpreted), (0x5A, _BELOW - 0x20))
        self.assertEqual(self._ends(shape, mutate={"codegen.py": (
            "if isinstance(insns, _RegionWords) and chain is None else None)",
            "if isinstance(insns, _RegionWords) else None)")}), (0x5A, 0), "MUTANT_SURVIVED")

    def test_a_guest_module_hands_on_too(self) -> None:
        # F runs on into X in a module: one that the build translates at a fixed address, which F of
        # the main image enters, and one that the game places when it loads it.
        there = _BELOW - 0x20
        load = [*_FRAME, boundary._addiu(_T8, _SP, _BELOW), boundary._sw(_T8, 0x10, _S1),
                boundary._lw(_A1, 0x10, _S1)]
        move = [boundary._addu(_SP, _A1, 0), boundary._lw(_RA, 0x1C, _S1), boundary._addiu(_V0, 0, 0x5A),
                boundary._jr(_RA), _NOP]
        unhanded = "options=options, handed=extra_handed,"
        for mutate, moved in (({}, there), ({"codegen.py": (unhanded, "options=options,")}, 0)):
            with self.subTest("at a fixed address", mutate=mutate), \
                    scratch_dir.TemporaryDirectory(prefix="chain_module_") as tmp:
                base, module = 0x2000, Path(tmp) / "module.elf"
                boundary._write_minimal_elf(module, tuple(map(_word, (*load, *move))), base=base,
                                            exported_entries=(base, base + 4 * len(load)))
                shape = Shape([boundary._ori(_T9, 0, base), boundary._jr(_T9), _NOP], (), ((0x5A, moved),))
                self.assertEqual(self._ends(shape, (f"--extra-elf={module}@0x{base:x}",), mutate=mutate),
                                 (0x5A, moved))
        # X is the function at the address after F's in the module's text.
        base, entry = 0x09000000, ladder.OVERLAY_MIX_OFF
        size = (ladder.OVERLAY_TABLE_TARGET_OFF - entry) // 4
        words = tuple(map(_word, (*load, *[_NOP] * (size - len(load)), *move)))
        image = bytearray(ladder.build_overlay_prx(ladder.OVERLAYS[0]))
        struct.pack_into(f"<{len(words)}I", image, ladder.OVERLAY_TEXT_FILE_OFFSET + entry, *words)
        unhanded = "flow=flow, options=options, handed=handed))\n                    nwords"
        for mutate, moved in (({}, there), ({"codegen.py": (
                unhanded, unhanded.replace(", handed=handed", ""))}, 0)):
            with self.subTest("placed by the game", mutate=mutate), \
                    scratch_dir.TemporaryDirectory(prefix="chain_module_") as tmp:
                module = Path(tmp) / "module.prx"
                module.write_bytes(image)
                exe, output = boundary._build_depth_probe(
                    (boundary._jr(_RA), _NOP), Path(tmp), codegen_args=(f"--extra-elf={module}@runtime",),
                    runtime_module=(entry, base + entry + 0xC, words), mutate=mutate)
                if exe is None:
                    self.fail(f"BUILD_FAILED\n{output}")
                rc, output, fields = boundary._run_depth_probe(exe, 0, "host-entry", hex(base + entry))
                self.assertEqual(rc, 0, output)
                self.assertEqual((fields["interp"], fields["v0"], fields["sp"] - _PROBE_SP),
                                 (0, 0x5A, moved), output)

    def test_a_body_in_a_chain_stays_in_c_and_gets_no_resume_point(self) -> None:
        # Neither the LLVM backend nor a resume point knows what the body was handed. G is no part
        # of the chain, in the main image or in a guest module.
        base, module_at = 0x08900000, 0x08A00000
        words, (f,), _firsts, (g, x) = _image_of({"": _cut_shapes()["below, for good, cut at [1]"]}, base)
        there = [*_FRAME, boundary._lw(_A1, 0x10, _S1), boundary._addu(_SP, _A1, 0), boundary._jr(_RA), _NOP,
                 boundary._jr(_RA), _NOP]
        with scratch_dir.TemporaryDirectory(prefix="chain_text_") as tmp:
            image, module = Path(tmp) / "image.elf", Path(tmp) / "module.elf"
            boundary._write_minimal_elf(image, words, base=base)
            boundary._write_minimal_elf(module, tuple(map(_word, there)), base=module_at, exported_entries=(
                module_at, module_at + 0x10, module_at + 0x1C))
            chain = {f, x, module_at, module_at + 0x10}

            def generate(name: str, *args: str, mutation: tuple[str, str] | None = None) -> Path:
                work = Path(tmp) / name
                work.mkdir()
                run = subprocess.run(
                    [sys.executable, str(boundary._mutated_copy(CODEGEN, work, mutation)), str(image),
                     str(work / "g.c"), "--base=0", "--profile=none", f"--extra-elf={module}@0x{module_at:x}",
                     *args], cwd=ROOT, capture_output=True, text=True, check=False,
                    env={**os.environ, "PYTHONPATH": str(ROOT / "tools")})
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                return work

            def kept_in_c(work: Path) -> set[int]:
                rows = json.loads((work / "g_llvm.json").read_text(encoding="ascii"))["fallbacks"]
                return {int(row["address"], 16) for row in rows if "bodies of a chain" in row["reason"]}

            self.assertEqual(kept_in_c(generate("llvm", "--backend=llvm")), chain)
            for name, unhanded, lost in (
                ("main", "dispatch_boundaries=dispatch_boundaries, handed=handed))\n            emitted", {f, x}),
                ("module", "handed=extra_handed, **extra_boundary_args))\n                emitted",
                 {module_at, module_at + 0x10})):
                with self.subTest(mutant=f"the lowering of the {name} image is not told"):
                    dropped = unhanded.replace("handed=handed", "handed=None").replace("=extra_handed", "=None")
                    self.assertEqual(kept_in_c(generate(name, "--backend=llvm", mutation=(unhanded, dropped))),
                                     chain - lost)
            text = "".join(path.read_text(encoding="ascii")
                           for path in sorted(generate("resume", "--state-resume").glob("g_[0-9]*.c")))
            bodies = {int(name, 16): body for name, body in
                      re.findall(r"(?ms)^void f_([0-9a-f]{8})\(CpuState \*s\) \{(.*?)^\}", text)}
            resumable = {entry for entry, body in bodies.items() if "SR_STATE_RESUME_TEST();" in body}
            self.assertLessEqual({g, module_at + 0x1C}, resumable)
            self.assertTrue(resumable.isdisjoint(chain))
            self.assertTrue(all("sr_tail_hand_on(" in bodies[entry] or "sr_tail_take(" in bodies[entry]
                                for entry in chain))

    def _ends(self, shape: Shape, extra: tuple[str, ...] = (), *, a0: int = 0,
              interpreted: tuple[str, ...] = (), mode: tuple[str, ...] = (),
              mutate: dict[str, tuple[str, str]] | None = None) -> tuple[int, int]:
        """What F gives in an image of ``shape`` alone: v0, and how far $sp ends above the caller's.
        ``interpreted`` names the bodies left to the interpreter, and ``mode`` is the probe's."""
        words, functions, _firsts, others = _image_of({"": shape})
        at = dict(zip(("F", *shape.entries), (*functions, *others[1:]), strict=True))
        with scratch_dir.TemporaryDirectory(prefix="chain_") as tmp:
            exe, output = boundary._build_depth_probe(words, Path(tmp), mutate=mutate, codegen_args=(
                *extra, *(f"--omit-aot=0x{at[name]:08x}" for name in interpreted)))
            if exe is None:
                self.fail(f"BUILD_FAILED\n{output}")
            rc, output, fields = boundary._run_depth_probe(exe, a0, *mode)
            self.assertEqual(rc, 0, output)
        return fields["r2"], fields["r3"] - _PROBE_SP


class HandedSpStateTests(unittest.TestCase):
    """The entries that the build finds a chain has to hand something (handed_sp_state in
    tools/codegen.py). Every other body is generated as if there were no such analysis."""

    def _handed(self, shape: Shape) -> dict[str, set[int]]:
        """What the build names in an image of ``shape`` alone, by its labels; 29 stands for a chain
        that may be away from its frame."""
        words, (f,), _firsts, others = _image_of({"": shape})
        with scratch_dir.TemporaryDirectory(prefix="handed_") as tmp:
            path = Path(tmp) / "fixture.elf"
            boundary._write_minimal_elf(path, words, base=boundary._PROBE_BASE)
            elf = codegen.Elf(str(path))
        entries, ranges = codegen.analyze(elf)
        names = {f: "F", **dict(zip(others, ("G", *shape.entries), strict=True))}
        return {names[entry]: set(registers) for entry, registers in
                codegen.handed_sp_state(elf, ranges, set(entries)).items()}

    def test_the_cuts_that_matter_are_named(self) -> None:
        # The word is handed on where the first cut parts its load from its move. On a round trip the
        # code after the others comes back, or frees the frame, and has to know that the chain may be
        # away. The code that stays there writes no $sp.
        for name, shape in _cut_shapes().items():
            expected = {label: {_A1} if label == "L1" else {_SP} for label in shape.entries
                        if label == "L1" or "for good" not in name}
            with self.subTest(name):
                self.assertEqual(self._handed(shape), expected)

    def test_the_chains_are_named_with_what_they_hand_on(self) -> None:
        a1, word, both, away = {_A1}, {_S2}, {_A1, _S2}, {_SP}
        expected: dict[str, dict[str, set[int]]] = {
            "a load and a move in delay slots": {"X": a1},
            "a move that F runs on into": {"X": a1},
            "a load held across a call": {"X": {_S0}},
            "a loaded word that the body between copies": {"X": {_A2}, "Y": a1},
            "a branch to the move": {"X": a1},
            "a likely branch with the load in its slot": {"X": a1},
            "a move of a word that one of two ways loaded": {"X": a1, "U": away},
            "a copy of the other stack's $sp that the next body moves": {"X": word},
            "on through other stacks in the next body": {"X": both | {_A2}, "Z": word | away | {_A2}},
            "a body that moves a loaded word in every round": {"X": a1 | away},
            "a body that moves a loaded word and is called again": {"X": a1, "U": away},
            "below, back on one of two ways": {"X": a1, "Y": away},
            "below, back on one of two ways that F left": {"X": away, "Y": away},
            "below, back to the entry $sp, loaded after a register jump": {"X": a1},
            "below, back above the entry $sp, left after a jump": {"X": away},
            "below, a frame there that a body makes and the next one frees": {"X": a1, "Y": away, "Z": away},
            "below, back and there again": {"X": both, "Y": word | away, "Z": word | away},
            "below, back and there again by a copy": {
                "X": a1, "Y": away, "Z": word | away, "P": word | away},
        }
        shapes = _chain_shapes()
        for name, handed in expected.items():
            with self.subTest(name):
                self.assertEqual(self._handed(shapes[name]), handed)

    def test_a_program_that_only_looks_like_a_chain_names_nothing(self) -> None:
        load, move = boundary._lw(_A1, 0x10, _S1), boundary._addu(_SP, _A1, 0)
        other = [*_FRAME, boundary._addiu(_T8, _SP, _BELOW), boundary._sw(_T8, 0x10, _S1)]
        leaf = [boundary._lw(_RA, 0x1C, _S1), boundary._addiu(_V0, 0, 0x5A), boundary._jr(_RA), _NOP]
        x: list[Item] = ["X", move, *leaf]
        elsewhere, go = [*other, boundary._lw(_SP, 0x10, _S1)], [_j("X"), _NOP]
        programs: dict[str, list[Item]] = {
            "another value replaces the word": [*other, load, boundary._addiu(_A1, _SP, -0x40), *go, *x],
            "X replaces the word before it moves the register":
                [*other, load, *go, "X", boundary._addiu(_A1, _SP, -0x40), move, *leaf],
            "X links over the word before it moves the register":
                [*other, boundary._lw(_RA, 0x10, _S1), *go, "X", _jal("ON"), _NOP, "ON",
                 boundary._addu(_SP, _RA, 0), *leaf],
            "a callee may change the register": [*other, load, _jal("G"), _NOP, *x],
            "the link of a jal to the next word replaces the word":
                [*other, boundary._lw(_RA, 0x10, _S1), _jal("ON"), _NOP, "ON", *go,
                 "X", boundary._addu(_SP, _RA, 0), *leaf],
            "a call hands nothing on": [*other, load, _jal("X"), _NOP, *leaf, *x],
            "a register jump names no target": [*other, load, *_to("X"), *x],
            "the slot of a return does not run on into X": [*other, boundary._jr(_RA), load, *x],
            # The free of an alloca looks the same, and the pieces after it are judged as before.
            "F goes to another stack by `lw sp`, and X moves another register":
                [*elsewhere, *go, "X", boundary._addu(_SP, _S1, 0), *leaf],
            "F is on another stack, and X keeps its own $sp for Y":
                [*elsewhere, *go, "X", boundary._addu(_S0, _SP, 0), _j("Y"), _NOP,
                 "Y", boundary._addu(_SP, _S0, 0), *leaf],
        }
        for name, code in programs.items():
            labels = tuple(item for item in code if item in ("X", "Y"))
            with self.subTest(name):
                self.assertEqual(self._handed(Shape(code, labels, ((0, 0),))), {})
        for name, shape in _stack_shapes().items():
            with self.subTest(name):
                self.assertEqual(self._handed(shape), {})

    def test_a_chain_that_is_still_away_tells_every_piece_past_a_register_jump(self) -> None:
        # X goes to the other stack with a word that F loaded, and on through a register. The build
        # tells the pieces: one that moves a register into $sp which it did not set (MOVES, X), one that
        # frees stack which it did not make (FREES), and one that goes on to such a one (ON), but no
        # function with a frame of its own (OWN). When X came back before the jump, it tells nobody,
        # and nor does it for a word that X loaded itself, as the base sees that one.
        load, move = boundary._lw(_A1, 0x10, _S1), boundary._addu(_SP, _A1, 0)
        ret = [boundary._jr(_RA), _NOP]
        rest: list[Item] = ["MOVES", boundary._addu(_SP, _S0, 0), *ret, "FREES", *_epilogue(0x20, 0),
                            "ON", _j("FREES"), _NOP, "OWN", *_FRAME, boundary._addu(_FP, _SP, 0),
                            boundary._addu(_SP, _FP, 0), *_epilogue(0x20, 0)]
        # OTHER saved $ra in its frame. The register jump may lead to its epilogue.
        rest += ["OTHER", *_FRAME, *_to("FREES")]
        entries, away = ("X", "MOVES", "FREES", "ON", "OWN", "OTHER"), {_SP}
        for name, code, expected in (
            ("still away", [*_FRAME, load, _j("X"), _NOP, "X", move, *_to("MOVES")],
             {"X": {_A1, _SP}, "MOVES": away, "FREES": away, "ON": away}),
            ("came back", [*_FRAME, load, _j("X"), _NOP, "X", move, boundary._addu(_SP, _S1, 0), *_to("MOVES")],
             {"X": {_A1}}),
            ("its own word", [*_FRAME, _j("X"), _NOP, "X", load, move, *_to("MOVES")], {}),
        ):
            with self.subTest(name):
                self.assertEqual(self._handed(Shape([*code, *rest], entries, ((0, 0),))), expected)

    def test_the_slot_of_a_likely_branch_runs_on_the_taken_way_alone(self) -> None:
        # The slot replaces the word for X, and Y gets it.
        load, move = boundary._lw(_A1, 0x10, _S1), boundary._addu(_SP, _A1, 0)
        shape = Shape([*_FRAME, load, _branch(0x14, _A0, 0, "X"), boundary._addiu(_A1, _SP, -0x40),
                       _j("Y"), _NOP, "X", move, boundary._jr(_RA), _NOP,
                       "Y", move, boundary._jr(_RA), _NOP], ("X", "Y"), ((0, 0),))
        self.assertEqual(self._handed(shape), {"Y": {_A1}})

    def test_a_load_that_no_entry_leads_to_is_data(self) -> None:
        # Between F's return and X lies a word that reads as `lw a1, 0x10(s1)`. It hands X a loaded
        # word only as code: where the analyzer has made it an entry, or an entry leads to it.
        words = (boundary._jr(_RA), _NOP, boundary._lw(_A1, 0x10, _S1), boundary._addu(_SP, _A1, 0),
                 boundary._jr(_RA), _NOP)
        base, x = 0x1000, 0x100C
        elf, ranges = _Words(words, base), [(base, base + 4 * len(words))]
        self.assertEqual(codegen.handed_sp_state(elf, ranges, {base, x}), {})
        self.assertEqual(codegen.handed_sp_state(elf, ranges, {base, x, x - 4}), {x: {_A1}})

    def test_a_jump_the_loader_leaves_or_cannot_relocate_names_no_way(self) -> None:
        # In a relocatable module an unrelocated `j` leads out of the module, and a relocation that
        # straddles the word refuses every body with it: neither may end the analysis.
        base, x = 0x1000, 0x100C
        words = (boundary._lw(_A1, 0x10, _S1), boundary._j(x), _NOP, boundary._addu(_SP, _A1, 0),
                 boundary._jr(_RA), _NOP)
        elf, ranges = _Words(words, base), [(base, base + 4 * len(words))]
        self.assertEqual(codegen.handed_sp_state(elf, ranges, {base, x}), {x: {_A1}})
        for name, sites in (("unrelocated", ()), ("straddled", (base + 5,))):
            model = types.SimpleNamespace(
                relocatable=True, site=lambda at, sites=sites: types.SimpleNamespace(kind="jump26")
                if at in sites else None)
            space = codegen.AddressSpace("sr_test_module_base", "m0", relocations=model)
            with self.subTest(name), unittest.mock.patch.object(codegen, "ADDRESS_SPACE", space):
                self.assertEqual(codegen.handed_sp_state(elf, ranges, {base, x}), {})

    def test_only_the_bodies_of_the_chain_change(self) -> None:
        # Not the entry body and G, and once F loads nothing none of them.
        shape = _cut_shapes()["below and back by a register, cut at [1, 3]"]
        load, plain = boundary._lw(_A1, 0x10, _S1), boundary._addiu(_A1, _SP, -0x40)
        for code, chain in ((shape.code, {"F", "L1", "L3"}),
                            ([plain if item == load else item for item in shape.code], set())):
            words, (f,), _firsts, others = _image_of({"": shape._replace(code=code)})
            entries = {boundary._PROBE_BASE: "E", f: "F", **dict(zip(others, ("G", *shape.entries), strict=True))}
            elf, ranges = _Words(words, boundary._PROBE_BASE), [
                (boundary._PROBE_BASE, boundary._PROBE_BASE + 4 * len(words))]
            handed = codegen.handed_sp_state(elf, ranges, set(entries))
            changed = {name for entry, name in entries.items()
                       if codegen.emit_function(elf, entry, ranges, set(entries), handed=handed)
                       != codegen.emit_function(elf, entry, ranges, set(entries))}
            self.assertEqual(changed, chain)

    def test_the_analysis_takes_time_in_step_with_the_code(self) -> None:
        # One entry with 6,000 loads and moves in a row. The first version searched back to the entry
        # from each load: 9.3 s for a sixth of this, where this takes a fraction of a second.
        words = (boundary._lw(_A1, 0x10, _S1), _NOP, boundary._addu(_SP, _A1, 0)) * 6000 + (
            boundary._jr(_RA), _NOP)
        base = 0x08900000
        elf, ranges = _Words(words, base), [(base, base + 4 * len(words))]
        started = time.process_time()
        codegen.handed_sp_state(elf, ranges, {base, base + 4 * 9002})
        self.assertLess(time.process_time() - started, 10)


class _Words:
    """Words from ``base``, read as code generation reads an image."""

    def __init__(self, words: tuple[int, ...], base: int) -> None:
        self.words, self.base = words, base

    def read_at_vaddr(self, addr: int, size: int) -> bytes | None:
        index = (addr - self.base) >> 2
        if size != 4 or addr & 3 or not 0 <= index < len(self.words):
            return None
        return (self.words[index] & 0xFFFFFFFF).to_bytes(4, "little")


if __name__ == "__main__":
    unittest.main()
