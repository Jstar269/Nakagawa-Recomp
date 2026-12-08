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

_A1, _A2, _S0, _T8, _T9, _SP, _V0, _RA = 5, 6, 16, 24, 25, 29, 2, 31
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


if __name__ == "__main__":
    unittest.main()
