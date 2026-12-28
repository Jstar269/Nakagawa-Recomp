# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The backend-neutral lowering plan (``tools/lowering_plan.py``, #330).

The LLVM backend renders only the plan; the C emitter still makes the same
decisions itself. Until ``emit_function`` consumes the plan, the drift guard here
holds the two together: for every function the LLVM backend lowers in a real
codegen run over the cosimulation's source-owned guest, the plan's native labels,
continuation exits, checked CALLs, dispatched CALLs, TAIL records, returns and
preemption points must equal what ``emit_function`` wrote in C for that function.
A transfer rule changed on one side only fails here. The decoder tests pin a few
operand orders a renderer depends on.
"""

from __future__ import annotations

from collections import Counter
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import codegen  # noqa: E402
import codegen_llvm  # noqa: E402
import lowering_plan as P  # noqa: E402
from test_enhancement_package import _AcePartsFixture  # noqa: E402

BASE = 0x08900000


def plan_signature(plan: P.FunctionPlan) -> dict:
    labels, calls, dispatches, tails, yields, returns = set(), [], [], [], [], 0
    for step in plan.steps:
        if isinstance(step, P.Label):
            labels.add(step.addr)
        if not isinstance(step, P.Transfer):
            continue
        t, resume = step, (step.addr + 8) & 0xFFFFFFFF
        if t.kind == "call":
            if t.symbol is not None:
                calls.append((t.addr, t.symbol))
            else:
                dispatches.append((t.target, resume))
        elif t.kind == "call-computed":
            dispatches.append((None, resume))
        elif t.kind == "tail-computed":
            tails.append((None, None))
        elif t.kind == "return":
            returns += t.target_reg == 31
        elif t.kind == "jump-tail" or t.kind == "branch-tail":
            tails.append((t.target, t.symbol))
        if t.kind in ("jump-self", "jump-label", "branch-label") and t.backward:
            yields.append(t.addr)
    tails += [(e.target, e.symbol) for e in plan.exits]
    ops = [step for step in plan.steps if isinstance(step, P.Op)]
    ops += [step.slot for step in plan.steps if isinstance(step, P.Transfer) and step.slot]
    return {"labels": sorted(labels), "continuations": sorted(e.target for e in plan.exits),
            "calls": sorted(calls), "dispatches": Counter(dispatches), "tails": Counter(tails),
            "returns": returns, "yields": sorted(yields),
            "sv_checks": sorted((addr, reg, value) for addr, checks in plan.sv_checks.items()
                                for reg, value in checks),
            "cache_notes": sorted(op.addr for op in ops if op.kind == "cache_note"
                                  or op.kind.startswith("dcache_") and op.aux),
            "gpu_notices": sorted(_gpu_notice(op) for op in ops if op.kind.startswith("dcache_"))}


def _gpu_notice(op) -> tuple:
    """A data-cache op's renderer notice (#3754): its line's base register and displacement, or
    all of RAM."""
    if op.kind == "dcache_line":
        return (op.addr, "line", op.src[0], op.imm)
    return (op.addr, "all", None, None)


def _addr(text: str) -> int:
    return int(text.rstrip("u"), 16)


def c_signature(text: str) -> dict:
    """The same facts, read from emit_function's C for one function."""
    # Each TAIL record, with a `_t` or `s->pc` target bound to the literal it was loaded from.
    tails: list[tuple[int | None, str | None]] = []
    for match in re.finditer(r"(?:uint32_t _t = (0x[0-9a-f]{8}u); )?(?:s->pc = (0x[0-9a-f]{8}u); )?"
                             r"sr_tail_record\(s, ([^,]+), ([^,]+),", text):
        loaded_t, loaded_pc, target, fn = match.groups()
        fn = None if fn == "NULL" else fn
        if target.startswith("0x"):
            tails.append((_addr(target), fn))
        elif target == "_t" and loaded_t:
            tails.append((_addr(loaded_t), fn))
        elif target == "s->pc" and loaded_pc:
            tails.append((_addr(loaded_pc), fn))
        else:
            tails.append((None, fn))
    calls = [(_addr(pc), sym) for pc, sym in re.findall(
        r"sr_aot_return_boundary_begin\(s, 0x[0-9a-f]{8}u, (0x[0-9a-f]{8}u), 1u\)\) return; "
        r"(\w+)\(s\);", text)]
    dispatches = [(None if target == "_t" else _addr(target), _addr(resume)) for target, resume in
                  re.findall(r"dispatch_call_checked\(s, (0x[0-9a-f]{8}u|_t), (0x[0-9a-f]{8}u)\)\) return;",
                             text)]
    yields = [_addr(pc) for pc in re.findall(r"SR_YIELD\(s, (0x[0-9a-f]{8}u)\); goto", text)]
    sv_checks = [(_addr(pc), int(reg), _addr(value)) for pc, reg, value in re.findall(
        r"sr_sv_check\(s, (0x[0-9a-f]{8}u), (\d+), (0x[0-9a-f]{8}u)\);", text)]
    cache_notes = [_addr(pc) for pc in re.findall(
        r"sr_begin\(s, (0x[0-9a-f]{8}u), 0x[0-9a-f]{8}u\); sr_stale_note_cache_op\(", text)]
    gpu_notices = [(_addr(pc), "line", int(reg), _addr(imm)) if kind == "line" else (_addr(pc), "all", None, None)
                   for pc, kind, reg, imm in re.findall(
        r"sr_begin\(s, (0x[0-9a-f]{8}u), 0x[0-9a-f]{8}u\); (?:sr_stale_note_cache_op\([^;]*\); )?"
        r"sr_dcache_(line|all)_notify_gpu\((?:\(uint32_t\)\(s->r\[(\d+)\] \+ (0x[0-9a-f]{8}u)\))?\);", text)]
    return {"labels": sorted(int(a, 16) for a in re.findall(r"^  L_([0-9a-f]{8}): ;$", text, re.M)),
            "continuations": sorted(int(a, 16) for a in re.findall(r"^  _sr_cont_([0-9a-f]{8}): ;$",
                                                                   text, re.M)),
            "calls": sorted(calls), "dispatches": Counter(dispatches), "tails": Counter(tails),
            "returns": text.count("SR_AOT_RETURN_CAPTURE(s,"), "yields": sorted(yields),
            "sv_checks": sorted(sv_checks), "cache_notes": sorted(cache_notes),
            "gpu_notices": sorted(gpu_notices)}


class DriftGuardTests(unittest.TestCase):
    """The plan and emit_function agree on every lowered function of a real build."""

    def _run(self, *options):
        captured = []
        self.bodies = {}
        real = codegen_llvm.lower

        def recording(cg, elf, start, ranges, known, *, c_text, **kwargs):
            plan_kwargs = {k: kwargs.get(k) for k in ("resume_owners", "resumable", "profile",
                                                       "dispatch_boundaries", "options")}
            plan = P.plan_function(cg, elf, start, ranges, known, **plan_kwargs)
            body = real(cg, elf, start, ranges, known, c_text=c_text, **kwargs)
            captured.append((start, c_text, plan))
            self.bodies[start] = body
            return body

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run([sys.executable, str(ROOT / "tests" / "fixtures" / "cosim" / "generate.py"),
                            "generate", "--out-dir", str(root / "fx")], check=True,
                           capture_output=True)
            codegen_llvm.lower = recording
            try:
                rc = codegen.main(["codegen.py", str(root / "fx" / "guest.prx"),
                                   str(root / "g_recomp.c"), f"--base=0x{BASE:08x}",
                                   "--backend=llvm", *options])
            finally:
                codegen_llvm.lower = real
        self.assertEqual(rc, 0)
        return captured

    def _check(self, captured):
        self.assertGreaterEqual(len(captured), 20)
        kinds = Counter()
        for start, c_text, plan in captured:
            with self.subTest(function=f"0x{start:08x}"):
                self.assertEqual(plan_signature(plan), c_signature(c_text))
            kinds.update(step.kind for step in plan.steps if isinstance(step, P.Transfer))
        # The corpus exercises every transfer kind but a self-jump, an in-body `j` and a
        # branch out of the body; the unit tests below cover those.
        self.assertLessEqual({"call", "call-computed", "tail-computed", "return", "jump-tail",
                              "branch-label"}, set(kinds))

    def test_plans_match_emit_function(self):
        self._check(self._run("--funcs-per-chunk=1"))

    def test_plans_match_emit_function_under_the_stack_census(self):
        self._check(self._run("--funcs-per-chunk=1", "--stack-census"))

    def test_plans_match_emit_function_under_static_verify_and_stale_detect(self):
        # #330: --static-verify and --stale-detect bodies are lowered, with each assertion
        # after the same word as in C. The plans carry every static-verify point of the
        # lowered bodies; a function kept in C keeps its points in its C body.
        captured = self._run("--funcs-per-chunk=1", "--static-verify", "--stale-detect")
        self._check(captured)
        placed = 0
        for start, body in self.bodies.items():
            lines = codegen_llvm.chunk_module("t.ll", [body], {}).render().splitlines()
            for i, line in enumerate(lines):
                match = re.search(r"call void @sr_llvm_sv_check\(ptr %s, i32 (\d+),", line)
                if not match:
                    continue
                # The last trace record before the call is its word's, closed, and nothing
                # between them leaves the block (the C check comes before any goto).
                begin = max(j for j in range(i) if "@sr_llvm_begin(ptr %s, i32 " in lines[j])
                with self.subTest(function=f"0x{start:08x}", line=line):
                    self.assertIn(f"@sr_llvm_begin(ptr %s, i32 {match.group(1)},", lines[begin])
                    between = lines[begin + 1:i]
                    self.assertTrue(any("@sr_llvm_end(" in l for l in between))
                    self.assertFalse([l for l in between if l.endswith(":")
                                      or l.strip().startswith(("br ", "ret "))])
                placed += 1
        self.assertEqual(placed, sum(len(checks) for _, _, plan in captured
                                     for checks in plan.sv_checks.values()))
        self.assertGreater(placed, 0)

    def test_plans_match_emit_function_with_every_body_split(self):
        # #1691: a split body's conditional edge into another entry is a TAIL transfer
        # to that entry's symbol, and a not-taken branch continues into the next entry.
        captured = self._run("--funcs-per-chunk=1", "--stack-census",
                             "--region-split-threshold=0")
        self._check(captured)
        transfers = [step for _, _, plan in captured for step in plan.steps
                     if isinstance(step, P.Transfer)]
        self.assertTrue(any(t.kind == "branch-tail" and t.symbol is not None for t in transfers))
        self.assertTrue(any(t.cond is not None and t.then_continuation is not None
                            for t in transfers))


class FakeElf:
    def __init__(self, words):
        self.words = words

    def read_at_vaddr(self, addr, size):
        if size != 4 or addr not in self.words:
            return None
        return self.words[addr].to_bytes(4, "little")


NOP, JR_RA = 0x00000000, 0x03E00008


def _plan(words):
    return P.plan_function(codegen, FakeElf(words), 0x1000, [(0x1000, 0x1100)], {0x1000})


def _plan_and_c(words, start=0x1000, known=None, options=None):
    elf, ranges, known = FakeElf(words), [(start, start + 0x100)], known or {start}
    plan = P.plan_function(codegen, elf, start, ranges, known, options=options)
    c_text = "\n".join(codegen.emit_function(elf, start, ranges, known, options=options))
    return plan, c_text


class InstructionFieldEvidenceTests(unittest.TestCase):
    def test_insert_mask_is_shifted_into_the_destination_and_zero_width_is_rejected(self):
        fields = 0x1F << 26 | 4 << 21 | 2 << 16 | 8 << 6 | 0x04
        insert = fields | 11 << 11  # ins v0, a0, 8, 4
        self.assertEqual(P.decode_op(0x1000, insert),
                         P.Op(0x1000, insert, "ins", 2, (2, 4), 8, 0xF00))
        with self.assertRaisesRegex(P.Unsupported, "INS with msb below lsb"):
            P.decode_op(0x1000, fields | 7 << 11)

    def test_standalone_syscall_and_break_keep_distinct_full_payloads(self):
        for funct, kind, code in ((0x0C, "syscall", 0xA1234), (0x0D, "break", 0xBCDEF)):
            with self.subTest(kind=kind):
                word = code << 6 | funct
                self.assertEqual(P.decode_op(0x1000, word),
                                 P.Op(0x1000, word, kind, imm=code))

    def test_shuffle_decoder_refuses_a_reserved_selector(self):
        fields = 0x1F << 26 | 4 << 16 | 2 << 11 | 0x20
        wsbh = fields | 2 << 6
        self.assertEqual(P.decode_op(0x1000, wsbh), P.Op(0x1000, wsbh, "wsbh", 2, (4,)))
        with self.assertRaisesRegex(P.Unsupported, "SPECIAL3 funct 0x20"):
            P.decode_op(0x1000, fields | 1 << 6)

    def test_sync_with_nonzero_stype_is_outside_the_plan(self):
        self.assertEqual(P.decode_op(0x1000, 0x0F), P.Op(0x1000, 0x0F, "nop"))
        with self.assertRaisesRegex(P.Unsupported, "SPECIAL funct 0x0f"):
            P.decode_op(0x1000, 0x4F)

class TransferBoundaryEvidenceTests(unittest.TestCase):
    RANGES = [(0x1000, 0x1100)]

    def plan(self, words, *, start=0x1000, known=None, **kwargs):
        return P.plan_function(codegen, FakeElf(words), start, self.RANGES,
                               {start} if known is None else known, **kwargs)

    def test_llvm_return_slot_syscall_is_dispatched_once_at_the_slot_pc(self):
        calls = []
        builder = codegen_llvm.L.Builder
        emit_call = builder.call

        def record_call(self, callee, args, *rest, **kwargs):
            if callee.name in {"sr_llvm_begin", "sr_raw_syscall"}:
                calls.append((callee.name, tuple(arg.value for arg in args[1:])))
            return emit_call(self, callee, args, *rest, **kwargs)

        for word, expected in ((0x000001CC, ("sr_raw_syscall", (7, 0x1004))),
                               (NOP, ("sr_llvm_begin", (0x1004, NOP)))):
            with self.subTest(slot=hex(word)):
                words = {0x1000: JR_RA, 0x1004: word}
                calls.clear()
                with mock.patch.object(builder, "call", record_call):
                    codegen_llvm.lower(codegen, FakeElf(words), 0x1000, self.RANGES, {0x1000}, c_text="")
                self.assertEqual(calls, [("sr_llvm_begin", (0x1000, JR_RA)), expected])

    def test_continuation_uses_an_address_only_at_a_dispatch_boundary(self):
        words = {0x1000: 0x24020001, 0x1004: JR_RA, 0x1008: NOP}
        target = 0x1004
        self.assertEqual(self.plan(words, dispatch_boundaries={target}).exits,
                         [P.ContinuationExit(target, None)])
        self.assertEqual(self.plan(words, known={0x1000, target}, dispatch_boundaries={0x1040}).exits,
                         [P.ContinuationExit(target, "f_00001004")])

    def test_branch_displacement_with_jr_function_bits_stays_a_branch(self):
        words = {0x1000: 0x14850008, 0x1004: NOP, 0x1008: JR_RA, 0x100C: NOP,
                 0x1024: JR_RA, 0x1028: NOP}  # bne a0, a1, 0x1024

        transfer = self.plan(words).steps[0]

        self.assertEqual((transfer.kind, transfer.target, transfer.cond),
                         ("branch-label", 0x1024, P.Cond("ne", 4, 5)))

    def test_static_verification_keeps_checks_at_generic_profile_sites(self):
        words = {0x1000: 0x24020001, 0x1004: 0x24420002, 0x1008: JR_RA, 0x100C: NOP}
        options = codegen.CodegenOptions(static_verify=True)
        # A synthetic address shared with the HST special-site map still runs normal code here.
        with mock.patch.object(codegen, "_SV_SPECIAL", {0x1000}):
            self.assertEqual(self.plan(words, options=options).sv_checks, {0x1004: ((2, 3),)})
            with self.assertRaisesRegex(P.Unsupported, "title-profile special site"):
                self.plan(words, profile="hst", options=options)

    def test_jump_to_an_owned_resume_label_stays_in_the_body(self):
        start, resume = 0x1000, 0x1010
        words = dict(zip(range(start, 0x1020, 4), (
            0x27BDFFE0, 0xAFBF001C, 0x08000404, NOP,   # allocate frame, save $ra, jump to the tail
            0x8FBF001C, 0x27BD0020, JR_RA, NOP,        # restore $ra and release the frame
        ), strict=True))
        elf = FakeElf(words)
        catalog = codegen.build_entry_catalog({start, resume}, self.RANGES, elf=elf)
        known = {addr for addr, info in catalog.items() if info.callable}
        resume_owners = {addr: info.owner for addr, info in catalog.items() if info.resumable}
        self.assertEqual(resume_owners, {resume: start})

        plan = P.plan_function(codegen, elf, start, self.RANGES, known, resume_owners=resume_owners)
        jump = next(step for step in plan.steps if isinstance(step, P.Transfer))

        self.assertIn(P.Label(resume), plan.steps)
        self.assertEqual((jump.kind, jump.target, jump.symbol), ("jump-label", resume, None))

    def test_separately_entered_jr_slot_falls_through_to_the_loop(self):
        words = {0x1000: 0x03200008, 0x1004: 0x24420001, 0x1008: 0x24A5FFFF,
                 0x100C: 0x14A0FFFC, 0x1010: NOP, 0x1014: JR_RA, 0x1018: NOP}

        plan = self.plan(words, start=0x1004)

        entry = plan.steps.index(P.Label(plan.start))
        self.assertTrue(plan.entry_label)
        # Labels may split a fall-through path without changing its effects.
        effects = [step for step in plan.steps[entry + 1:] if not isinstance(step, P.Label)]
        slot = P.Op(0x1004, words[0x1004], "addi", 2, (2,), 1)
        decrement = P.Op(0x1008, words[0x1008], "addi", 5, (5,), 0xFFFFFFFF)
        self.assertEqual(effects[:2], [slot, decrement])
        branch, fallthrough = effects[2:]
        self.assertEqual((branch.addr, branch.kind, branch.target, branch.cond),
                         (0x100C, "branch-label", 0x1000, P.Cond("ne", 5)))
        self.assertEqual((fallthrough.addr, fallthrough.kind), (0x1014, "return"))
        target = plan.steps.index(P.Label(branch.target))
        tail = plan.steps[target + 1]
        self.assertEqual((tail.kind, tail.target_reg, tail.slot), ("tail-computed", 25, slot))

    def test_conditional_self_edge_keeps_the_loop_preemption_marker(self):
        words = {0x1000: 0x1480FFFF, 0x1004: NOP, 0x1008: JR_RA, 0x100C: NOP}

        plan = self.plan(words)
        transfer = next(step for step in plan.steps if isinstance(step, P.Transfer))

        self.assertEqual((transfer.kind, transfer.target, transfer.backward),
                         ("branch-label", 0x1000, True))


class EntrySpTests(unittest.TestCase):
    BIND_FP = 29 << 21 | 30 << 11 | 0x21
    LOWER_SP = 0x09 << 26 | 29 << 21 | 29 << 16 | 0xFFE0
    SW_SP_FP = 0x2B << 26 | 30 << 21 | 29 << 16 | 0x10
    LW_SP_FP = 0x23 << 26 | 30 << 21 | 29 << 16 | 0x10
    LW_SP_A0 = 0x23 << 26 | 4 << 21 | 29 << 16

    def test_a_body_that_frees_an_alloca_is_lowered_and_restores_its_entry_sp(self):
        plan, c_text = _plan_and_c({0x1000: self.BIND_FP, 0x1004: self.SW_SP_FP,
                                    0x1008: self.LOWER_SP, 0x100C: self.LW_SP_FP,
                                    0x1010: JR_RA, 0x1014: NOP})
        self.assertIsNotNone(plan)
        self.assertIn("s->r[29] = _sp_entry; return;", c_text)

    def test_a_body_that_loads_foreign_memory_stays_in_c(self):
        words = {0x1000: self.LW_SP_A0, 0x1004: JR_RA, 0x1008: NOP}
        with self.assertRaisesRegex(P.Unsupported, r"loads \$sp"):
            P.plan_function(codegen, FakeElf(words), 0x1000, [(0x1000, 0x1100)], {0x1000})

    def test_both_bodies_of_a_split_load_of_sp_stay_in_c(self):
        # The entry 0x1000 loads the word that the entry 0x1010 moves into $sp. Either one is
        # lowered in a program without the other.
        lw_a1, move_sp_a1 = 0x23 << 26 | 4 << 21 | 5 << 16, 5 << 21 | 29 << 11 | 0x21
        elf = FakeElf({0x1000: lw_a1, 0x1004: 0x02 << 26 | 0x1010 >> 2, 0x1008: NOP, 0x100C: NOP,
                       0x1010: move_sp_a1, 0x1014: JR_RA, 0x1018: NOP})
        ranges, known = [(0x1000, 0x101C)], {0x1000, 0x1010}
        handed = codegen.handed_loaded_words(elf, ranges, known)
        self.assertEqual(handed, {0x1010: {5}})
        for entry in sorted(known):
            with self.subTest(entry=hex(entry)):
                self.assertTrue(P.plan_function(codegen, elf, entry, ranges, known).steps)
                with self.assertRaisesRegex(P.Unsupported, r"one step of a \$sp load"):
                    P.plan_function(codegen, elf, entry, ranges, known, handed=handed)


class TransferRuleTests(unittest.TestCase):
    def test_self_jump_inner_jump_and_branch_out_match_the_c_emitter(self):
        j = lambda target: 0x02 << 26 | (target >> 2)            # noqa: E731
        beq_far = 0x04 << 26 | 4 << 21 | 5 << 16 | 0x0100        # beq r4, r5, +0x400: out of body
        for words in (
            {0x1000: j(0x1000), 0x1004: NOP},                      # spin wait
            {0x1000: NOP, 0x1004: j(0x1000), 0x1008: NOP},         # backward in-body jump
            {0x1000: beq_far, 0x1004: NOP, 0x1008: JR_RA, 0x100C: NOP},
        ):
            plan, c_text = _plan_and_c(words)
            self.assertEqual(plan_signature(plan), c_signature(c_text))

    def test_a_transfer_whose_delay_slot_is_the_entry_skips_the_entry_copy(self):
        # #3163: entered at 0x1004, the body loops back to the transfer at 0x1000, whose
        # delay slot is the entry word. The slot ran inline (or was annulled), so the
        # fall-through goes on at 0x1008, a label of its own, as in emit_function's C.
        bne = lambda rs, target, pc: 0x05 << 26 | rs << 21 | (((target - pc - 4) >> 2) & 0xFFFF)  # noqa: E731
        body = {0x1004: 0x24420001,                              # addiu v0, v0, 1 (entry, slot)
                0x1008: 0x24A5FFFF,                              # addiu a1, a1, -1
                0x100C: bne(5, 0x1000, 0x100C), 0x1010: NOP,     # back to the transfer
                0x1014: JR_RA, 0x1018: NOP, 0x2000: JR_RA, 0x2004: NOP}
        ranges, known = [(0x1000, 0x101C), (0x2000, 0x2008)], {0x1004, 0x2000}
        for name, owner in (("bne", bne(4, 0x1014, 0x1000)),
                            ("bnel", bne(4, 0x1014, 0x1000) | 0x40000000),
                            ("jal", 0x03 << 26 | 0x2000 >> 2),
                            ("jalr", 25 << 21 | 31 << 11 | 0x09),
                            ("bgezal", 0x01 << 26 | 4 << 21 | 0x11 << 16 | 0x03FF)):
            with self.subTest(owner=name):
                elf = FakeElf({0x1000: owner, **body})
                plan = P.plan_function(codegen, elf, 0x1004, ranges, known)
                c_text = "\n".join(codegen.emit_function(elf, 0x1004, ranges, known))
                self.assertTrue(plan.entry_label)
                transfer = next(step for step in plan.steps
                                if isinstance(step, P.Transfer) and step.addr == 0x1000)
                self.assertEqual(transfer.then_label, 0x1008)
                self.assertIn(P.Label(0x1008), plan.steps)
                self.assertEqual(plan_signature(plan), c_signature(c_text))

    def test_operand_order_of_register_shifts_and_moves(self):
        srav = 5 << 21 | 6 << 16 | 7 << 11 | 0x07                 # srav r7, r6, r5
        movz = 5 << 21 | 6 << 16 | 7 << 11 | 0x0A                 # movz r7, r5, r6
        lwl = 0x22 << 26 | 5 << 21 | 6 << 16 | 0xFFFC             # lwl r6, -4(r5)
        self.assertEqual(P.decode_op(0, srav), P.Op(0, srav, "ashrv", 7, (6, 5)))
        self.assertEqual(P.decode_op(0, movz), P.Op(0, movz, "movz", 7, (6, 5)))
        self.assertEqual(P.decode_op(0, lwl), P.Op(0, lwl, "lwl", 6, (6, 5), 0xFFFFFFFC))

    def test_cache_hooks_match_the_c_emitter_in_a_body_and_a_delay_slot(self):
        # The cosimulation corpus has no `cache`, so the drift guard compares none there.
        cache = 0x2F << 26 | 4 << 21 | 0x10 << 16 | 0x40          # cache 0x10, 0x40(r4)
        words = {0x1000: cache, 0x1004: JR_RA, 0x1008: cache}
        options = codegen.CodegenOptions(stale_detect=True)
        plan, c_text = _plan_and_c(words, options=options)
        self.assertEqual(plan_signature(plan)["cache_notes"], [0x1000, 0x1008])
        self.assertEqual(c_signature(c_text)["cache_notes"], [0x1000, 0x1008])
        plan, c_text = _plan_and_c(words)
        self.assertEqual(plan_signature(plan)["cache_notes"], [])
        self.assertEqual(c_signature(c_text)["cache_notes"], [])
        # The address is the base register (rs, not the op in rt) plus the sign-extended
        # displacement, as codegen._effect_cache computes it.
        back = 0x2F << 26 | 4 << 21 | 0x10 << 16 | 0xFFF8        # cache 0x10, -8(r4)
        self.assertEqual(P.decode_op(0, back, stale_detect=True),
                         P.Op(0, back, "cache_note", None, (4,), 0xFFFFFFF8))
        self.assertEqual(P.decode_op(0, back), P.Op(0, back, "nop"))

    def test_data_cache_renderer_notices_match_the_c_emitter_in_a_body_and_a_delay_slot(self):
        # #3754: a data-cache write-back or invalidate tells the renderer which RAM the GE may
        # now read anew: the line an address names (ops 0x19, 0x1A, 0x1B) or all of it (op
        # 0x14, which picks its line by cache index). The stale detector's hook, when on,
        # still comes first. Every other op, 0x10 and 0x18 among them, tells it nothing.
        cache = lambda op, imm: 0x2F << 26 | 4 << 21 | op << 16 | (imm & 0xFFFF)  # noqa: E731
        for op, kind in ((0x19, "line"), (0x1A, "line"), (0x1B, "line"), (0x14, "all")):
            words = {0x1000: cache(op, 0x40), 0x1004: JR_RA, 0x1008: cache(op, -8)}
            line = kind == "line"
            expected = [(0x1000, kind, 4 if line else None, 0x40 if line else None),
                        (0x1008, kind, 4 if line else None, 0xFFFFFFF8 if line else None)]
            for stale_detect in (False, True):
                with self.subTest(op=hex(op), stale_detect=stale_detect):
                    options = codegen.CodegenOptions(stale_detect=stale_detect)
                    plan, c_text = _plan_and_c(words, options=options)
                    self.assertEqual(plan_signature(plan), c_signature(c_text))
                    self.assertEqual(plan_signature(plan)["gpu_notices"], expected)
                    self.assertEqual(plan_signature(plan)["cache_notes"],
                                     [0x1000, 0x1008] if stale_detect else [])
                    self.assertEqual(P.decode_op(0, cache(op, -8), stale_detect=stale_detect),
                                     P.Op(0, cache(op, -8), f"dcache_{kind}", None, (4,),
                                          0xFFFFFFF8, int(stale_detect)))
        for op in (0x08, 0x10, 0x11, 0x13, 0x18, 0x1E):
            words = {0x1000: cache(op, 0x40), 0x1004: JR_RA, 0x1008: cache(op, -8)}
            with self.subTest(op=hex(op)):
                plan, c_text = _plan_and_c(words)
                self.assertEqual(plan_signature(plan), c_signature(c_text))
                self.assertEqual(plan_signature(plan)["gpu_notices"], [])
                self.assertNotIn("sr_dcache_", c_text)

    def test_forms_outside_the_plan_are_refused_with_a_reason(self):
        with self.assertRaisesRegex(P.Unsupported, "FPU at 0x00000010"):
            P.decode_op(0x10, 0x46000002)                          # mul.s
        with self.assertRaisesRegex(P.Unsupported, "COP0 at"):
            P.decode_op(0x10, 0x40026000)                          # mfc0
        with self.assertRaisesRegex(P.Unsupported, "INS with msb below lsb"):
            P.decode_op(0x10, 0x1F << 26 | 1 << 11 | 4 << 6 | 0x04)

    def test_each_body_word_is_decoded_once(self):
        # The scope pass decodes every non-control word; the emission pass reuses that
        # decode instead of repeating it. (A delay slot is decoded again by its transfer.)
        addu = 4 << 21 | 5 << 16 | 2 << 11 | 0x21                  # addu v0, a0, a1
        words = {0x1000: addu, 0x1004: addu, 0x1008: JR_RA, 0x100C: NOP}
        real = P.decode_op
        calls = Counter()

        def counting(addr, w, **kwargs):
            calls[addr] += 1
            return real(addr, w, **kwargs)

        with mock.patch.object(P, "decode_op", counting):
            plan, c_text = _plan_and_c(words)
        self.assertEqual(plan_signature(plan), c_signature(c_text))
        self.assertEqual((calls[0x1000], calls[0x1004]), (1, 1))

    def test_load_plan_preserves_signedness_at_each_width(self):
        for opcode, width, signed in ((0x20, 1, 1), (0x21, 2, 1), (0x23, 4, 0),
                                      (0x24, 1, 0), (0x25, 2, 0)):
            with self.subTest(opcode=opcode):
                load = opcode << 26 | 4 << 21 | 2 << 16 | 0xFFFC  # load v0, -4(a0)
                plan = _plan({0x1000: load, 0x1004: JR_RA, 0x1008: NOP})
                self.assertEqual(plan.steps[0],
                                 P.Op(0x1000, load, "load", 2, (4,), 0xFFFFFFFC, signed, width))

    def test_store_conditional_plan_keeps_base_before_value(self):
        sc = 0x38 << 26 | 4 << 21 | 2 << 16 | 0xFFFC  # sc v0, -4(a0)
        plan = _plan({0x1000: sc, 0x1004: JR_RA, 0x1008: NOP})

        self.assertEqual(plan.steps[0], P.Op(0x1000, sc, "sc", 2, (4, 2), 0xFFFFFFFC, width=4))

    def test_unaligned_store_plan_keeps_base_before_value(self):
        swr = 0x2E << 26 | 4 << 21 | 2 << 16 | 0xFFFC  # swr v0, -4(a0)
        plan = _plan({0x1000: swr, 0x1004: JR_RA, 0x1008: NOP})

        self.assertEqual(plan.steps[0], P.Op(0x1000, swr, "swr", None, (4, 2), 0xFFFFFFFC, width=4))

    def test_syscall_plan_preserves_the_full_code_in_a_return_slot(self):
        code = 0xA1234
        syscall = code << 6 | 0x0C
        plan = _plan({0x1000: JR_RA, 0x1004: syscall})
        transfer = plan.steps[0]

        self.assertEqual((transfer.kind, transfer.target_reg, transfer.slot_syscall),
                         ("return", 31, code))
        self.assertIsNone(transfer.slot)

    def test_variable_import_reference_is_kept_in_c(self):
        words = {0x1000: 0x3C020123, 0x1004: JR_RA, 0x1008: NOP}  # lui v0, 0x123
        space = codegen.AddressSpace(patched={0x1000: "hi16"})
        with mock.patch.object(codegen, "ADDRESS_SPACE", space):
            with self.assertRaisesRegex(P.Unsupported, "variable-import reference site"):
                P.plan_function(codegen, FakeElf(words), 0x1000, [(0x1000, 0x100C)], {0x1000})


class EnhancementFallbackTests(_AcePartsFixture):
    def test_verified_ace_load_wait_stays_in_c(self):
        address = f"0x{self.loader:08x}"
        with tempfile.TemporaryDirectory() as tmp_dir:
            tmp = Path(tmp_dir)
            for ace in (False, True):
                with self.subTest(ace=ace):
                    rc, output, files = self._codegen(
                        tmp, f"ace-{ace}", self.package(ace=ace), self.symbols(),
                        extra=("--backend=llvm",))
                    self.assertEqual(rc, 0, output)
                    manifest = json.loads(files["out_llvm.json"])
                    if ace:
                        self.assertIn({"address": address, "reason": "enhancement-package ace_parts site"},
                                      manifest["fallbacks"])
                        self.assertNotIn(address, manifest["lowered"])
                    else:
                        self.assertIn(address, manifest["lowered"])


if __name__ == "__main__":
    unittest.main()
