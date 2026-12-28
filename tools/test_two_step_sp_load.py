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
register at the end (#5961), or the name both stop by.
"""

from __future__ import annotations

import shutil
import unittest
from pathlib import Path

try:
    from tools import scratch_dir
    from tools import test_dispatch_call_boundary as boundary
except ModuleNotFoundError:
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


if __name__ == "__main__":
    unittest.main()
