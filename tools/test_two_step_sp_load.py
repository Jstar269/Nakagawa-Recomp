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

The fixtures run through the depth probe of tools/test_dispatch_call_boundary.py: generated,
compiled and run natively, and with one body left to the interpreter (`--omit-aot`). A mutant
is applied to a scratch copy of its source, never to the checkout.

RareShapeTests runs rare shapes of code translated and in the interpreter, and compares every
register at the end (#5961). One of them is the load whose two steps lie in two bodies: the
transfer between them hands the mark of the loaded word on. HandedLoadedWordsTests holds which
programs the build finds that shape in (handed_loaded_words in tools/codegen.py), and SplitLoadTests
has a mutant for each part of the way the mark takes.
"""

from __future__ import annotations

import shutil
import sys
import types
import unittest
import unittest.mock
from collections.abc import Callable
from pathlib import Path

try:
    from tools import scratch_dir
    from tools import test_dispatch_call_boundary as boundary
except ModuleNotFoundError:
    import scratch_dir  # type: ignore[no-redef]
    import test_dispatch_call_boundary as boundary  # type: ignore[no-redef]

if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
import codegen


ROOT = Path(__file__).resolve().parent.parent
CC = shutil.which("gcc")
#: The sources a mutant here changes (a scratch copy of), by the name the probe takes.
MUTATED_SOURCES = {
    "codegen.py": ROOT / "tools" / "codegen.py",
    "guest_interp.c": ROOT / "src" / "rt" / "guest_interp.c",
    "recomp.c": ROOT / "src" / "rt" / "recomp.c",
}

_A1, _A2, _S0, _S1, _S2, _S3, _T8, _T9, _SP, _V0, _RA = 5, 6, 16, 17, 18, 19, 24, 25, 29, 2, 31
_NOP = 0
_PROBE_SP = boundary._PROBE_SP
_SWITCHED = _PROBE_SP - 0x60   # the other stack's $sp each switch below loads
_F = "--omit-aot=0x00001010"   # F, the body that loads $sp, left to the interpreter

Run = tuple[int, str, dict[str, int]]
Blocks = dict[str, Callable[[dict[str, int]], list[int]]]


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


def _link(blocks: Blocks) -> tuple[tuple[int, ...], dict[str, int]]:
    """The probe's program with ``blocks`` laid out from 0x1010, F first, and each block's address.
    A block gives its words from those addresses. Each but F gets a dead `jal` too, which makes it
    an entry of its own."""
    at = dict.fromkeys(blocks, boundary._PROBE_BASE)
    words: list[int] = []
    for _ in range(2):      # the sizes give the addresses, then the addresses the words
        words = []
        for name, block in blocks.items():
            at[name] = boundary._PROBE_BASE + 4 * (4 + len(words))
            words += block(at)
    entries = [word for name in blocks if name != "F" for word in (boundary._jal(at[name]), _NOP)]
    return boundary._probe_program(words + entries), at


def _bne_a0(words: int) -> int:
    """`bne a0, zero` over ``words`` words, its delay slot included."""
    return boundary._i(0x05, 4, 0, words)


#: F's prologue: its frame, and the other stack's pointer in memory, addressed through a copy of
#: $sp that the frame walk does not know.
_OTHER_STACK = [boundary._addiu(_SP, _SP, -0x20), boundary._addiu(_T8, _SP, -0x40),
                boundary._ori(_T9, _SP, 0), boundary._sw(_T8, 0x10, _T9),
                boundary._sw(_RA, 0x1C, _SP)]
#: Back to F's caller on the stack $sp is on, v0 = 0x5A.
_BACK = [boundary._lw(_RA, 0x1C, _T9), boundary._addiu(_V0, 0, 0x5A), boundary._jr(_RA), _NOP]
_LEAF = [boundary._jr(_RA), _NOP]


def _split_load(shape: str) -> tuple[tuple[int, ...], dict[str, int]]:
    """F loads the other stack's pointer into a register, and X, an entry of its own, moves it into
    $sp and returns there: v0 = 0x5A, v1 = _SWITCHED. The program and its blocks' addresses.

    ``shape`` says how the word gets there: "j", "slots" (the load and the move in delay slots),
    "falls" (F runs on into X), "call" (in s0, and a call of G returns at X), "chain" (through Y,
    which copies the word), "branch" (a branch, with a0 = 0) or "likely" (its likely form, with the
    load in the slot). With another a0 those two leave F's frame as it was: v0 = 0x5B.
    """
    load, move = boundary._lw(_A1, 0x10, _T9), boundary._addu(_SP, _A1, 0)
    stay = [boundary._addiu(_V0, 0, 0x5B), boundary._lw(_RA, 0x1C, _T9), boundary._jr(_RA),
            boundary._addiu(_SP, _SP, 0x20)]
    blocks: Blocks = {
        "F": lambda at: [*_OTHER_STACK, load, boundary._j(at["X"]), _NOP],
        "X": lambda at: [move, *_BACK],
    }
    if shape == "slots":
        blocks["F"] = lambda at: [*_OTHER_STACK, boundary._j(at["X"]), load]
        blocks["X"] = lambda at: [*_BACK[:-1], move]
    elif shape == "falls":
        blocks["F"] = lambda at: [*_OTHER_STACK, load]
    elif shape == "call":
        blocks["F"] = lambda at: [*_OTHER_STACK, boundary._lw(_S0, 0x10, _T9),
                                  boundary._jal(at["G"]), _NOP]
        blocks["X"] = lambda at: [boundary._addu(_SP, _S0, 0), *_BACK]
        blocks["G"] = lambda at: _LEAF
    elif shape == "chain":
        blocks = {
            "F": lambda at: [*_OTHER_STACK, load, boundary._j(at["Y"]), _NOP],
            "Y": lambda at: [boundary._addu(_A2, _A1, 0), boundary._j(at["X"]), _NOP],
            "X": lambda at: [boundary._addu(_SP, _A2, 0), *_BACK],
        }
    elif shape in ("branch", "likely"):
        opcode, slot = (0x04, _NOP) if shape == "branch" else (0x14, load)
        blocks["F"] = lambda at: [
            *_OTHER_STACK, load if shape == "branch" else _NOP,
            boundary._i(opcode, 4, 0, (at["X"] - at["F"]) // 4 - 7), slot, *stay]
    elif shape != "j":
        raise ValueError(shape)
    return _link(blocks)


def _split_load_or_alloca() -> tuple[tuple[int, ...], dict[str, int]]:
    """X moves a1 into $sp. With a0 = 0 it is the other stack's pointer that F loaded: T returns
    there, v0 = 0x5A, v1 = _SWITCHED. With another a0 it is F's own lowered $sp, an alloca: U frees
    F's frame, v0 = 0x5B, v1 = _PROBE_SP."""
    return _link({
        "F": lambda at: [*_OTHER_STACK, _bne_a0(4), _NOP,
                         boundary._lw(_A1, 0x10, _T9), boundary._j(at["X"]), _NOP,
                         boundary._addiu(_A1, _SP, -0x40), boundary._j(at["X"]), _NOP],
        "X": lambda at: [boundary._addu(_SP, _A1, 0), boundary._lw(_RA, 0x1C, _T9),
                         _bne_a0(3), _NOP, boundary._j(at["T"]), _NOP, boundary._j(at["U"]), _NOP],
        "T": lambda at: [boundary._addiu(_V0, 0, 0x5A), *_LEAF],
        "U": lambda at: [boundary._addiu(_V0, 0, 0x5B), boundary._jr(_RA),
                         boundary._addiu(_SP, _SP, 0x60)],
    })


def _jump(target: int, by: str) -> list[int]:
    """To ``target`` by `j`, or through a register (``by`` = "jr")."""
    return [boundary._j(target), _NOP] if by == "j" else [
        boundary._ori(_T8, 0, target), boundary._jr(_T8), _NOP]


def _round_trip(offset: int, by: str = "") -> tuple[tuple[int, ...], dict[str, int]]:
    """F loads the pointer of a stack ``offset`` from its own, X runs G there and comes back to F's
    frame, above where X was entered, and P frees that frame: v0 = 0x5A, v1 = _PROBE_SP. With
    ``by``, F goes on to Y that way (_jump), and Y loads the pointer."""
    load = boundary._lw(_A1, 0x10, _S1)
    frame = [boundary._addiu(_SP, _SP, -0x20), boundary._addiu(_T8, _SP, offset),
             boundary._ori(_S1, _SP, 0), boundary._sw(_T8, 0x10, _S1), boundary._sw(_RA, 0x1C, _SP),
             boundary._addu(_S0, _SP, 0), boundary._addiu(_SP, _SP, -0x10)]
    first: Blocks = {"F": lambda at: [*frame, load, boundary._j(at["X"]), _NOP]} if not by else {
        "F": lambda at: [*frame, *_jump(at["Y"], by)],
        "Y": lambda at: [load, boundary._j(at["X"]), _NOP]}
    return _link({
        **first,
        "X": lambda at: [boundary._addu(_SP, _A1, 0), boundary._jal(at["G"]), _NOP,
                         boundary._addu(_SP, _S0, 0), boundary._j(at["P"]), _NOP],
        "P": lambda at: [boundary._lw(_RA, 0x1C, _SP), boundary._addiu(_V0, 0, 0x5A),
                         boundary._jr(_RA), boundary._addiu(_SP, _SP, 0x20)],
        "G": lambda at: _LEAF,
    })


def _on_through_other_stacks() -> tuple[tuple[int, ...], dict[str, int]]:
    """Y, which F reaches through a register, loads the pointers of three stacks below F's. X goes to
    the first, and Z on to the second, the lowest, and the third, the highest: v0 = 0x5A,
    v1 = _PROBE_SP - 0x220."""
    slots = ((_A1, 0x10, -0x400), (_A2, 0x14, -0x600), (_S2, 0x18, -0x200))
    return _link({
        "F": lambda at: [boundary._addiu(_SP, _SP, -0x20), boundary._ori(_T9, _SP, 0),
                         boundary._sw(_RA, 0x1C, _SP),
                         *(word for _register, slot, offset in slots for word in (
                             boundary._addiu(_T8, _SP, offset), boundary._sw(_T8, slot, _T9))),
                         *_jump(at["Y"], "jr")],
        "Y": lambda at: [*(boundary._lw(register, slot, _T9) for register, slot, _offset in slots),
                         boundary._j(at["X"]), _NOP],
        "X": lambda at: [boundary._addu(_SP, _A1, 0), boundary._j(at["Z"]), _NOP],
        "Z": lambda at: [boundary._addu(_SP, _A2, 0), boundary._addu(_SP, _S2, 0), *_BACK],
    })


def _a_copy_of_the_other_sp_handed_on() -> tuple[tuple[int, ...], dict[str, int]]:
    """F goes to the other stack, keeps a copy of its $sp and comes back, and X goes there again by
    that copy: v0 = 0x5A, v1 = _SWITCHED. No loaded word is moved in X, but the copy counts as one."""
    return _link({
        "F": lambda at: [*_OTHER_STACK, boundary._addu(_S0, _SP, 0), boundary._lw(_SP, 0x10, _T9),
                         boundary._addu(_S2, _SP, 0), boundary._jal(at["G"]), _NOP,
                         boundary._addu(_SP, _S0, 0), boundary._j(at["X"]), _NOP],
        "X": lambda at: [boundary._addu(_SP, _S2, 0), *_BACK],
        "G": lambda at: _LEAF,
    })


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the generated depth probe")
class SplitLoadTests(unittest.TestCase):
    """The mark of a loaded word on its way to the body that moves the word into $sp: with a mutant
    of any part, F's caller ends on the wrong stack or too low on its own. RareShapeTests has the
    unmutated runs."""

    #: The $sp F's caller is left with when the switch is undone, and after a round trip whose
    #: return X did not see: P's entry $sp.
    _UNDONE, _TOO_LOW = _PROBE_SP, _PROBE_SP - 0x20

    def _assert_mutants_fail(self, program: tuple[tuple[int, ...], dict[str, int]], wrong_v1: int,
                             mutants: dict[str, tuple[str, str, str]], *, interpreted: str = "",
                             codegen_args: tuple[str, ...] = ()) -> None:
        """Each mutant (its source, the text and the replacement) runs to the end, with T, P or X
        having run (v0 = 0x5A), and leaves F's caller at ``wrong_v1``. ``interpreted`` names the
        blocks left to the interpreter."""
        words, at = program
        args = (*codegen_args, *(f"--omit-aot=0x{at[name]:08x}" for name in interpreted))
        for name, (source, old, new) in mutants.items():
            with self.subTest(mutant=name), scratch_dir.TemporaryDirectory(prefix="split_load_") as tmp:
                self.assertIn(source, MUTATED_SOURCES)
                exe, output = boundary._build_depth_probe(words, Path(tmp), codegen_args=args,
                                                          mutate={source: (old, new)})
                if exe is None:
                    self.fail(f"{name}: MUTANT_BUILD_FAILED (not a semantic kill)\n{output}")
                rc, output, fields = boundary._run_depth_probe(exe, 0)
                if rc != 0 or fields.get("v0") != 0x5A:
                    self.fail(f"{name}: WRONG_REASON (rc={rc}, v0={fields.get('v0')})\n{output}")
                self.assertEqual(fields.get("v1"), wrong_v1, f"{name}: MUTANT_SURVIVED\n{output}")
                print(f"{name}: MUTANT_EXECUTED_AND_SEMANTIC_TEST_FAILED")

    def test_the_build_finds_and_emits_what_is_handed_on(self) -> None:
        hands, tail = "{emit_marks_handed_on(ctx.hands, target)}", "{emit_tail_transfer("
        known = "G(target), ADDRESS_SPACE.symbol(target, resume_owners), resumable or "
        self._assert_mutants_fail(_split_load("j"), self._UNDONE, {
            "W1-no-shape-is-found": (
                "codegen.py", "    if not moves:\n        return {}\n", "    return {}\n"),
            "W2-a-j-hands-nothing-on": (
                "codegen.py", f"{hands}{tail}{known}addr", f"{tail}{known}addr"),
            "W3-a-taken-register-is-entered-decided": (
                "codegen.py", "for reg in notes.sources - taken}}", "for reg in notes.sources}}"),
            "W4-the-marks-are-taken-after-the-yield": (
                "codegen.py", "    if notes.taken:   # before the yield",
                '    out.append(f"    SR_YIELD(s, {G(start)});")\n    if notes.taken:   # before the yield'),
        })
        self._assert_mutants_fail(_split_load("falls"), self._UNDONE, {
            "W5-running-on-hands-nothing-on": (
                "codegen.py", f"{hands}{tail}{known}target", f"{tail}{known}target"),
        })
        self._assert_mutants_fail(_split_load("branch"), self._UNDONE, {
            "W6-a-branch-hands-nothing-on": (
                "codegen.py", "tail = emit_marks_handed_on(ctx.hands, target) + emit_tail_transfer(",
                "tail = emit_tail_transfer("),
        }, codegen_args=("--region-split-threshold=0",))
        self._assert_mutants_fail(_split_load("call"), self._UNDONE, {
            "W7-a-call-ends-every-mark": (
                "codegen.py", "_CALL_SAVED_MARKS = _AWAY | sum(1 << reg for reg in _CALL_SAVED_GPRS)",
                "_CALL_SAVED_MARKS = _AWAY"),
        })
        self._assert_mutants_fail(_split_load("chain"), self._UNDONE, {
            "W8-a-copy-of-a-loaded-word-is-none": (
                "codegen.py", "            elif held:\n", "            elif held and source == 29:\n"),
        })
        self._assert_mutants_fail(_a_copy_of_the_other_sp_handed_on(), self._UNDONE, {
            "W9-a-copy-of-the-other-sp-is-no-loaded-word": (
                "codegen.py", "_AWAY = 1 << 32", "_AWAY = 0"),
        })

    def test_the_build_hands_on_to_an_entry_that_has_no_body(self) -> None:
        # X is left to the interpreter, so F reaches it by its address and not by its body.
        hands, tail = "{emit_marks_handed_on(ctx.hands, target)}", "{emit_tail_transfer("
        split = ("--region-split-threshold=0",)
        for shape, name, old, new, codegen_args in (
            ("j", "W10-a-j-to-an-address", f"{hands}{tail}'_t', None, resumable or addr",
             f"{tail}'_t', None, resumable or addr", ()),
            ("falls", "W11-running-on-to-an-address", f"{hands}\"\n", '"\n', ()),
            ("branch", "W12-a-branch-to-an-address",
             f"      if (_c) {{{{ {{{{ s->pc = {{G(target)}}; {hands}",
             "      if (_c) {{ {{ s->pc = {G(target)}; ", split),
            ("likely", "W13-a-likely-branch-to-an-address",
             f"{{_delay_inline}} {{{{ s->pc = {{G(target)}}; {hands}",
             "{_delay_inline} {{ s->pc = {G(target)}; ", split),
        ):
            self._assert_mutants_fail(_split_load(shape), self._UNDONE, {
                f"{name}-hands-nothing-on": ("codegen.py", old, new)},
                interpreted="X", codegen_args=codegen_args)

    def test_the_runtime_carries_the_marks(self) -> None:
        self._assert_mutants_fail(_split_load("j"), self._UNDONE, {
            "R1-the-drain-drops-the-marks": (
                "guest_interp.c", "{ next.target, next.loaded,", "{ next.target, 0u,"),
        })
        self._assert_mutants_fail(_split_load("j"), self._UNDONE, {
            "R2-an-interpreted-step-takes-no-marks": (
                "guest_interp.c", "words->mask = sr_tail_take_loaded(entry, frame_end);",
                "(void)sr_tail_take_loaded(entry, frame_end); words->mask = 0u;"),
            "R3-the-marks-do-not-outlive-the-dispatchers-yield": (
                "recomp.c", "    sr_tail_handed = handed;\n", ""),
        }, interpreted="X")
        self._assert_mutants_fail(_split_load("j"), self._UNDONE, {
            "R4-an-interpreted-call-hands-no-marks-on": (
                "guest_interp.c", "{ pc, loaded_words.mask, entry_sp }", "{ pc, 0u, entry_sp }"),
        }, interpreted="F")
        self._assert_mutants_fail(_split_load("chain"), self._UNDONE, {
            "R5-an-interpreted-step-hands-no-marks-on": (
                "guest_interp.c", "sr_tail_hand_loaded(loaded_words.mask);", "sr_tail_hand_loaded(0u);"),
        }, interpreted="Y")

    def test_a_piece_is_back_anywhere_in_the_live_frame(self) -> None:
        below, above = _round_trip(-0x200), _round_trip(0x200)
        self._assert_mutants_fail(below, self._TOO_LOW, {
            "B1-generated-code-knows-only-its-own-entry-sp": (
                "codegen.py", '_SP_RETURNS % ("_sp_frame" if notes.taken else "_sp_entry")',
                '_SP_RETURNS % "_sp_entry"'),
            "B2-a-piece-without-a-frame-never-comes-back": (
                "codegen.py", "if exact and not taken else {}", "if exact else {}"),
            "B3-the-drain-hands-no-frame-on": (
                "guest_interp.c", "frame_sp : chain.restores ? chain.restore_sp : 0u };",
                "frame_sp : 0u };"),
        })
        self._assert_mutants_fail(below, self._TOO_LOW, {
            "B4-an-interpreted-call-hands-no-frame-on": (
                "guest_interp.c", "{ pc, loaded_words.mask, entry_sp }", "{ pc, loaded_words.mask, 0u }"),
        }, interpreted="F")
        self._assert_mutants_fail(below, self._TOO_LOW, {
            "B5-an-interpreted-step-knows-only-its-own-entry-sp": (
                "guest_interp.c", "&& after < frame_end;", "&& after < *frame_sp;"),
        }, interpreted="X")
        self._assert_mutants_fail(above, self._TOO_LOW, {
            "B6-an-interpreted-step-never-comes-back-from-above": (
                "guest_interp.c", "(left_sp != 0u ? left_sp : *frame_sp)",
                "(left_sp != 0u ? left_sp : frame_end)"),
        }, interpreted="X")

    def test_a_chain_inside_another_knows_the_frame_around_it(self) -> None:
        # A computed step runs Y's direct successors in a chain of its own, and so does a native
        # body that an interpreted caller goes on in. The frame that F gives back is around both.
        blind = ("recomp.c", "call_boundary, drain, handed.frame_sp);", "call_boundary, drain, 0u);")
        self._assert_mutants_fail(_round_trip(-0x200, "jr"), self._TOO_LOW, {
            "B7-a-computed-steps-chain-knows-only-itself": blind})
        self._assert_mutants_fail(_round_trip(-0x200, "j"), self._TOO_LOW, {
            "B8-an-interpreted-callers-frame-is-forgotten": blind}, interpreted="F")

    def test_the_stack_census_keeps_the_verdict(self) -> None:
        census = ("--stack-census",)
        self._assert_mutants_fail(_split_load("j"), self._UNDONE, {
            "C1-the-census-wraps-a-body-that-hands-marks-on": (
                "codegen.py", "guest_sp_entry = bool(guest_exits or notes.hands)",
                "guest_sp_entry = bool(guest_exits)"),
        }, codegen_args=census)
        self._assert_mutants_fail(_split_load("j"), self._UNDONE, {
            "C2-an-interpreted-step-returns-without-its-release": (
                "guest_interp.c",
                "            if (tail_step && loaded_sp) sr_tail_note_exit(SR_TAIL_RELEASES, release_sp);\n",
                "#if !defined(SR_STACK_CENSUS_ENABLED)\n"
                "            if (tail_step && loaded_sp) sr_tail_note_exit(SR_TAIL_RELEASES, release_sp);\n"
                "#endif\n"),
        }, interpreted="X", codegen_args=census)
        self._assert_mutants_fail(_split_load_or_alloca(), self._UNDONE, {
            "C3-an-interpreted-step-hands-on-without-its-release": (
                "guest_interp.c",
                "sr_tail_record(s, pc, next_fn, release_sp, loaded_sp ? SR_TAIL_RELEASES : 0u);",
                "sr_tail_record(s, pc, next_fn, 0u, 0u);"),
        }, interpreted="X", codegen_args=census)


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


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the generated depth probe")
class RareShapeTests(unittest.TestCase):
    """Rare shapes of code, each translated and in the interpreter (#5961)."""

    def _registers(self, words: tuple[int, ...], a0: int, codegen_args: tuple[str, ...] = (),
                   text_words: int | None = None) -> dict[str, int]:
        """r0..r31, hi and lo at the end of a run, and how many instructions it interpreted."""
        with scratch_dir.TemporaryDirectory(prefix="rare_shape_") as tmp:
            exe, output = boundary._build_depth_probe(
                words, Path(tmp), codegen_args=codegen_args, text_words=text_words)
            if exe is None:
                self.fail(f"BUILD_FAILED\n{output}")
            rc, output, fields = boundary._run_depth_probe(exe, a0)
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
                if not any(arg.startswith("--omit-aot=") for arg in codegen_args):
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

    def _assert_split(self, words: tuple[int, ...], at: dict[str, int], v0: int, v1: int, *,
                      a0: int = 0, interpreted: str = "X",
                      also: tuple[tuple[str, ...], ...] = ()) -> None:
        """_assert_as_interpreted, with each block of ``interpreted`` alone in the interpreter too."""
        entries = tuple(address for name, address in at.items() if name != "F")
        alone = tuple((f"--omit-aot=0x{at[name]:08x}",) for name in interpreted)
        self._assert_as_interpreted(words, entries, v0, v1, a0=a0, also=(*alone, *also))

    def test_a_loaded_word_that_another_body_moves_into_sp(self) -> None:
        # The mark of a loaded word ended with the body that loaded it, so the body that moved it
        # restored its entry $sp over the stack it had switched to: v1 = _PROBE_SP in every tier
        # but the one that interprets both.
        for shape in ("j", "slots", "falls", "call", "chain"):
            with self.subTest(shape=shape):
                words, at = _split_load(shape)
                x = f"--omit-aot=0x{at['X']:08x}"
                self._assert_split(words, at, 0x5A, _SWITCHED,
                                   interpreted="XY" if shape == "chain" else "X",
                                   also=(("--stack-census",), ("--stack-census", x),
                                         ("--promote-registers",)) if shape == "j" else ())

    def test_a_branch_to_the_body_that_moves_the_loaded_word(self) -> None:
        # A branch carries X's code into F. Split at its entries, F leaves for X there.
        split = "--region-split-threshold=0"
        for shape in ("branch", "likely"):
            words, at = _split_load(shape)
            for a0, v0, v1 in ((0, 0x5A, _SWITCHED), (1, 0x5B, _PROBE_SP)):
                with self.subTest(shape=shape, a0=a0):
                    self._assert_split(words, at, v0, v1, a0=a0, interpreted="", also=(
                        (split,), (split, f"--omit-aot=0x{at['X']:08x}")))

    def test_a_move_in_another_body_of_a_word_that_only_one_way_loaded(self) -> None:
        words, at = _split_load_or_alloca()
        for a0, v0, v1 in ((0, 0x5A, _SWITCHED), (1, 0x5B, _PROBE_SP)):
            with self.subTest(a0=a0):
                self._assert_split(words, at, v0, v1, a0=a0)

    def test_a_round_trip_to_a_stack_another_body_loaded(self) -> None:
        # X is a piece of F's frame, so it is back anywhere in it, not only below its own entry
        # $sp, and from a stack above as well as from one below.
        for offset in (-0x200, 0x200):
            for by in ("", "j", "jr"):
                with self.subTest(offset=offset, by=by):
                    words, at = _round_trip(offset, by)
                    self._assert_split(words, at, 0x5A, _PROBE_SP, interpreted="YX" if by else "X")

    def test_a_change_between_other_stacks_in_two_bodies_is_no_return(self) -> None:
        # Once X has left F's frame, the frame's end is no end of Z's.
        words, at = _on_through_other_stacks()
        self._assert_split(words, at, 0x5A, _PROBE_SP - 0x220, interpreted="YXZ")

    def test_a_copy_of_the_other_stacks_sp_that_another_body_moves(self) -> None:
        words, at = _a_copy_of_the_other_sp_handed_on()
        self._assert_split(words, at, 0x5A, _SWITCHED)

    def test_a_branch_into_code_outside_the_named_sections(self) -> None:
        # Before #5961 only a jump or a call gave such code a function, so the run stopped at
        # the branch.
        for name, branch in (("beq", 0x10A00000), ("beql", 0x50A00000), ("b", 0x10000000)):
            with self.subTest(name):
                words, text_words, x = _branch_out_of_the_named_code(branch, 0)
                self._assert_as_interpreted(words, (x,), 0x5A, _PROBE_SP, text_words=text_words)


class HandedLoadedWordsTests(unittest.TestCase):
    """The programs the build finds a load of $sp split over two bodies in
    (handed_loaded_words in tools/codegen.py). Every other program is generated as before."""

    def _handed(self, words: tuple[int, ...]) -> dict[int, set[int]]:
        """The answer for ``words``, with the entries that the analyzer finds in them."""
        with scratch_dir.TemporaryDirectory(prefix="handed_words_") as tmp:
            path = Path(tmp) / "fixture.elf"
            boundary._write_minimal_elf(path, words, base=boundary._PROBE_BASE)
            elf = codegen.Elf(str(path))
        entries, ranges = codegen.analyze(elf)
        return {entry: set(registers) for entry, registers in
                codegen.handed_loaded_words(elf, ranges, set(entries)).items()}

    def test_the_split_shapes_are_found_with_their_registers(self) -> None:
        for shape, expected in (
            ("j", {"X": {_A1}}), ("slots", {"X": {_A1}}), ("falls", {"X": {_A1}}),
            ("call", {"X": {_S0}}), ("chain", {"Y": {_A1}, "X": {_A2}}),
            ("branch", {"X": {_A1}}), ("likely", {"X": {_A1}}),
        ):
            with self.subTest(shape=shape):
                words, at = _split_load(shape)
                self.assertEqual(self._handed(words), {at[name]: regs for name, regs in expected.items()})
        load, move = boundary._lw(_A1, 0x10, _T9), boundary._addu(_SP, _A1, 0)

        def copy_after(word: int) -> Blocks:
            """``word`` puts F on another stack, and X moves the copy of $sp that F takes there."""
            return {"F": lambda at: [*_OTHER_STACK, load, word, boundary._addu(_S2, _SP, 0),
                                     boundary._j(at["X"]), _NOP],
                    "X": lambda at: [boundary._addu(_SP, _S2, 0), *_BACK]}

        for name, (words, at), expected in (
            ("one of two ways", _split_load_or_alloca(), {"X": {_A1}}),
            ("there and back", _round_trip(0x200), {"X": {_A1}}),
            ("on through other stacks", _on_through_other_stacks(),
             {"X": {_A1, _A2, _S2}, "Z": {_A2, _S2}}),
            ("a copy of the other $sp", _a_copy_of_the_other_sp_handed_on(), {"X": {_S2}}),
            ("a copy after a move", _link(copy_after(move)), {"X": {_S2}}),
            ("a copy after an addition", _link(copy_after(boundary._addu(_SP, _SP, _A1))), {"X": {_S2}}),
            ("X is not next to F", _link({
                "F": lambda at: [*_OTHER_STACK, load, boundary._j(at["X"]), _NOP],
                "G": lambda at: _LEAF, "X": lambda at: [move, *_BACK]}), {"X": {_A1}}),
            # The slot of a likely branch runs on the taken way alone: only Y gets the word.
            ("a slot that replaces the word for X", _link({
                "F": lambda at: [*_OTHER_STACK, load, boundary._i(0x14, 4, 0, (at["X"] - at["F"]) // 4 - 7),
                                 boundary._addiu(_A1, _SP, -0x40), boundary._j(at["Y"]), _NOP],
                "X": lambda at: [move, *_BACK], "Y": lambda at: [move, *_BACK]}), {"Y": {_A1}}),
        ):
            with self.subTest(name):
                self.assertEqual(self._handed(words), {at[name]: regs for name, regs in expected.items()})

    def test_a_program_with_both_steps_in_one_body_hands_nothing_on(self) -> None:
        programs: list[tuple[int, ...]] = [
            _switch_through_a_register()[0], _switch_through_a_register(in_the_slot=False)[0],
            _switch_through_a_register(through_a_copy=True)[0],
            _an_alloca_through_a_register_that_held_a_loaded_word(),
            _an_alloca_whose_arithmetic_equals_the_loaded_word(),
            _a_loaded_word_held_across_a_call(_S0), _a_loaded_word_held_across_a_call(_T9),
            _there_and_back("move")[0], _there_and_back("load")[0],
            _a_copy_one_way_takes_on_another_stack()[0], _through_other_stacks(-0x400, -0x200)[0],
            *(_leaves_again(shape)[0] for shape in ("move", "addiu", "slot", "again", "known", "j")),
            *(_one_way_loses_the_loaded_word(by)[0] for by in ("call", "link")),
            *(_one_way_loads(shape)[0] for shape in ("plain", "later", "slots", "copy", "call")),
        ]
        for words in programs:
            with self.subTest(words=[f"{word:08x}" for word in words]):
                self.assertEqual(self._handed(words), {})

    def test_a_program_that_only_looks_like_it_hands_nothing_on(self) -> None:
        load, move = boundary._lw(_A1, 0x10, _T9), boundary._addu(_SP, _A1, 0)
        fp, x = 30, {"X": lambda at: [move, *_BACK]}
        programs: dict[str, Blocks] = {
            "another value replaces the word":
                {"F": lambda at: [*_OTHER_STACK, load, boundary._addiu(_A1, _SP, -0x40),
                                  boundary._j(at["X"]), _NOP], **x},
            "X replaces the word before it moves the register":
                {"F": lambda at: [*_OTHER_STACK, load, boundary._j(at["X"]), _NOP],
                 "X": lambda at: [boundary._addiu(_A1, _SP, -0x40), move, *_BACK]},
            "X links over the word before it moves the register":
                {"F": lambda at: [*_OTHER_STACK, boundary._lw(_RA, 0x10, _T9), boundary._j(at["X"]), _NOP],
                 "X": lambda at: [boundary._jal(at["X"] + 8), _NOP, boundary._addu(_SP, _RA, 0), *_BACK]},
            "a callee may change the register":
                {"F": lambda at: [*_OTHER_STACK, load, boundary._jal(at["G"]), _NOP], **x,
                 "G": lambda at: _LEAF},
            "the link of a jal to the next word replaces the word":
                {"F": lambda at: [*_OTHER_STACK, boundary._lw(_RA, 0x10, _T9),
                                  boundary._jal(at["F"] + 0x20), _NOP, boundary._j(at["X"]), _NOP],
                 "X": lambda at: [boundary._addu(_SP, _RA, 0), *_BACK]},
            "a call hands nothing on":
                {"F": lambda at: [*_OTHER_STACK, load, boundary._jal(at["X"]), _NOP, *_BACK], **x},
            "a register jump names no target (docs/ARCHITECTURE.md)":
                {"F": lambda at: [*_OTHER_STACK, load, boundary._ori(_T8, 0, at["X"]),
                                  boundary._jr(_T8), _NOP], **x},
            "an alloca's epilogue is an entry, and F loads other words":
                {"F": lambda at: [boundary._addiu(_SP, _SP, -0x20), boundary._sw(fp, 0x18, _SP),
                                  boundary._addu(fp, _SP, 0), boundary._lw(_A1, 0, 4),
                                  boundary._subu(_SP, _SP, _A1), boundary._j(at["P"]), _NOP],
                 "P": lambda at: [boundary._addu(_SP, fp, 0), boundary._lw(fp, 0x18, _SP),
                                  boundary._jr(_RA), boundary._addiu(_SP, _SP, 0x20)]},
            "F goes to another stack by `lw sp`, and X moves another register":
                {"F": lambda at: [*_OTHER_STACK, boundary._lw(_SP, 0x10, _T9), boundary._j(at["X"]), _NOP],
                 "X": lambda at: [boundary._addu(_SP, _T9, 0), *_BACK]},
            "F is on another stack, and X keeps its own $sp for Y":
                {"F": lambda at: [*_OTHER_STACK, boundary._lw(_SP, 0x10, _T9), boundary._j(at["X"]), _NOP],
                 "X": lambda at: [boundary._addu(_S0, _SP, 0), boundary._j(at["Y"]), _NOP],
                 "Y": lambda at: [boundary._addu(_SP, _S0, 0), *_BACK]},
            "the slot of a return does not run on into X":
                {"F": lambda at: [*_OTHER_STACK, *_LEAF[:-1], load], **x},
        }
        for name, blocks in programs.items():
            with self.subTest(name):
                words, at = _link(blocks)
                self.assertEqual(self._handed(words), {})
                # Each entry is generated as if there were no such analysis.
                self.assertNotIn("_loaded(", self._generated(words))

    def test_a_load_that_no_entry_leads_to_is_data(self) -> None:
        # Between F's return and X lies a word that reads as `lw a1, 0x10(t9)`. It hands X a loaded
        # word only as code: where the analyzer has made it an entry (as of a function after F's
        # return), or an entry leads to it.
        words, at = _link({"F": lambda at: [*_OTHER_STACK, *_LEAF, boundary._lw(_A1, 0x10, _T9)],
                           "X": lambda at: [boundary._addu(_SP, _A1, 0), *_BACK]})
        elf, ranges = _Words(words), [(boundary._PROBE_BASE, boundary._PROBE_BASE + 4 * len(words))]
        entries = {boundary._PROBE_BASE, *at.values()}
        self.assertEqual(codegen.handed_loaded_words(elf, ranges, entries), {})
        self.assertEqual(codegen.handed_loaded_words(elf, ranges, entries | {at["X"] - 4}),
                         {at["X"]: {_A1}})

    def _generated(self, words: tuple[int, ...], *, base: int = boundary._PROBE_BASE) -> str:
        """The C of every entry of ``words``, as code generation emits it for an executable."""
        elf = _Words(words, base)
        ranges = [(base, base + 4 * len(words))]
        known = {base, *(target for index, word in enumerate(words) if word >> 26 in (2, 3)
                         for target in [codegen.jump_target(base + 4 * index, word)])}
        handed = codegen.handed_loaded_words(elf, ranges, known)
        return "\n".join(line for entry in sorted(known)
                         for line in codegen.emit_function(elf, entry, ranges, known, handed=handed))

    def test_only_the_two_bodies_change(self) -> None:
        # The entry body and T are generated as without the analysis, and so are F and X once F
        # loads nothing.
        words, at = _split_load_or_alloca()
        plain = tuple(boundary._addiu(_A1, _SP, -0x40) if word == boundary._lw(_A1, 0x10, _T9)
                      else word for word in words)
        elf, ranges = _Words(words), [(boundary._PROBE_BASE, boundary._PROBE_BASE + 4 * len(words))]
        known = {boundary._PROBE_BASE, *at.values()}
        handed = codegen.handed_loaded_words(elf, ranges, known)
        changed = {name for name, entry in {"E": boundary._PROBE_BASE, **at}.items()
                   if codegen.emit_function(elf, entry, ranges, known, handed=handed)
                   != codegen.emit_function(elf, entry, ranges, known)}
        self.assertEqual(changed, {"F", "X"})
        self.assertNotIn("_loaded(", self._generated(plain))

    def test_a_modules_marks_name_the_address_it_was_loaded_at(self) -> None:
        words, at = _split_load("j")
        elf, ranges = _Words(words), [(boundary._PROBE_BASE, boundary._PROBE_BASE + 4 * len(words))]
        known = {boundary._PROBE_BASE, *at.values()}
        with unittest.mock.patch.object(codegen, "ADDRESS_SPACE",
                                        codegen.AddressSpace("sr_test_module_base", "m0")):
            handed = codegen.handed_loaded_words(elf, ranges, known)
            text = "\n".join(codegen.emit_function(elf, at["X"], ranges, known, handed=handed))
        self.assertIn(f"sr_tail_take_loaded((sr_test_module_base + 0x{at['X']:08x}u), &_sp_frame) & 0x20u;",
                      text)

    def test_a_jump_the_loader_leaves_or_cannot_relocate_names_no_way(self) -> None:
        # In a relocatable module an unrelocated `j` leads out of the module, and a relocation that
        # straddles the word refuses every body with it: neither may end the analysis.
        words, at = _split_load("j")
        jump = at["F"] + 4 * 6
        elf, ranges = _Words(words), [(boundary._PROBE_BASE, boundary._PROBE_BASE + 4 * len(words))]
        for name, sites in (("unrelocated", ()), ("straddled", (jump + 1,))):
            model = types.SimpleNamespace(
                relocatable=True, site=lambda at, sites=sites: types.SimpleNamespace(kind="jump26")
                if at in sites else None)
            space = codegen.AddressSpace("sr_test_module_base", "m0", relocations=model)
            with self.subTest(name), unittest.mock.patch.object(codegen, "ADDRESS_SPACE", space):
                self.assertEqual(codegen.handed_loaded_words(
                    elf, ranges, {boundary._PROBE_BASE, *at.values()}), {})


class _Words:
    """Words from ``base``, read as code generation reads an image."""

    def __init__(self, words: tuple[int, ...], base: int = boundary._PROBE_BASE) -> None:
        self.words, self.base = words, base

    def read_at_vaddr(self, addr: int, size: int) -> bytes | None:
        index = (addr - self.base) >> 2
        if size != 4 or addr & 3 or not 0 <= index < len(self.words):
            return None
        return (self.words[index] & 0xFFFFFFFF).to_bytes(4, "little")


if __name__ == "__main__":
    unittest.main()
