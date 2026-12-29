# SPDX-License-Identifier: GPL-3.0-or-later

"""The advisory analysis IR (#305): parity with the analyzer, round trips, annotations.

The IR is built from the CFG report that ``codegen.py --cfg-report`` writes, so
these tests run the real codegen on source-owned synthetic ELFs and check that the
IR's callables, blocks and owners match the report, that building it leaves the
report untouched, that its JSON round-trips, and that external annotations are
compared with the analyzer without ever changing what it decided.

``AnalysisIrModuleGateTests`` is the standing gate on whole modules: it runs the same chain
(codegen ``--cfg-report``, ``analysis_ir.py build``, ``analysis_ir.py verify``) on every
single-image module of the source-owned platform ladder, which carry imports, relocations, data
pointers, scheduler and FPU code and a filesystem workload, on the AOT/interpreter cosimulation
guest (``tests/fixtures/cosim``), and on the two PSPSDK showcase titles (``tests/fixtures/showcase``, built
when PSPDEV is present), and it checks that a wrong IR still fails ``verify``. It also runs
codegen on each module without ``--cfg-report`` and checks that every file codegen writes is
byte-identical to the run that wrote the report and built and verified the IR, so the analysis
output never changes the generated C. A change to the analyzer, to codegen's ownership map or to
the IR that breaks parity fails here instead of surfacing in a review of a private title.
"""

from __future__ import annotations

import copy
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from typing import NamedTuple
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
sys.path.insert(0, str(TOOLS))

import analysis_ir  # noqa: E402
import decompme_export  # noqa: E402

LADDER = ROOT / "tests" / "fixtures" / "platform_ladder"
sys.path.insert(0, str(LADDER))
import generate as ladder  # noqa: E402

SHOWCASE = ROOT / "tests" / "fixtures" / "showcase"
sys.path.insert(0, str(SHOWCASE))
import showcase  # noqa: E402

COSIM_GENERATOR = ROOT / "tests" / "fixtures" / "cosim" / "generate.py"
# mk/cosim_snapshot.mk: COSIM_BASE_ADDR, FUNCS_PER_CHUNK=1 and COSIM_CODEGEN_ARGS.
COSIM_BASE = 0x08900000
COSIM_CODEGEN_ARGS = ("--funcs-per-chunk=1", "--stack-census")
# Set by the hosted native/translation step that installs PSPDEV: there the showcase half of
# the module gate must run, so a missing PSPDEV fails instead of reporting NOT_RUN.
SHOWCASE_REQUIRED = "NK_ANALYSIS_IR_SHOWCASE_REQUIRED"

BASE = 0x1000
NOP = 0x00000000
JR_RA = 0x03E00008


def jal(target):
    return 0x0C000000 | ((target >> 2) & 0x03FFFFFF)


def write_elf(path: Path, words) -> None:
    """A minimal ET_EXEC with one executable PT_LOAD at BASE and no sections."""
    payload_off = 52 + 32
    blob = bytearray(payload_off + len(words) * 4)
    blob[:8] = b"\x7fELF\x01\x01\x01\x00"
    struct.pack_into("<HHIIIIIHHHHHH", blob, 16, 2, 8, 1, BASE, 52, 0, 0, 52, 32, 1, 0, 0, 0)
    struct.pack_into("<8I", blob, 52, 1, payload_off, BASE, BASE, len(words) * 4, len(words) * 4, 5, 4)
    for index, word in enumerate(words):
        struct.pack_into("<I", blob, payload_off + index * 4, word & 0xFFFFFFFF)
    path.write_bytes(blob)


def _clean_codegen_env() -> dict[str, str]:
    environment = os.environ.copy()
    for name in ("TITLE_EXTRA_SPANS", "HST_EXTRA_SPANS", "GAME_BASE"):
        environment.pop(name, None)
    return environment


# f_00001000: call f_00001020, then a counted loop, then return.
# f_00001020: return. f_00001028: a computed tail call through $t9.
CALL_LOOP_WORDS = (
    0x27BDFFF0,              # 0x1000 addiu sp, sp, -16
    jal(BASE + 0x20),        # 0x1004 jal 0x1020
    NOP,                     # 0x1008
    0x24840001,              # 0x100c addiu a0, a0, 1
    0x1485FFFE,              # 0x1010 bne a0, a1, 0x100c
    NOP,                     # 0x1014
    JR_RA,                   # 0x1018
    NOP,                     # 0x101c
    JR_RA,                   # 0x1020 f_00001020
    0x24020005,              # 0x1024 addiu v0, zero, 5 (delay slot)
)


class AnalysisIrTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)

    def _report(self, words, name="fixture"):
        elf = self.root / f"{name}.elf"
        write_elf(elf, words)
        out = self.root / name
        out.mkdir()
        report = out / "cfg.json"
        proc = subprocess.run(
            [sys.executable, str(TOOLS / "codegen.py"), str(elf), str(out / "out.c"), "--base=0",
             "--profile=none", "--funcs-per-chunk=2000", f"--cfg-report={report}"],
            cwd=ROOT, env=_clean_codegen_env(), capture_output=True, text=True, check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(report.read_text(encoding="utf-8"))

    def test_ir_ownership_matches_the_report_and_leaves_it_untouched(self):
        report = self._report(CALL_LOOP_WORDS)
        before = copy.deepcopy(report)
        ir = analysis_ir.build_ir(report)
        self.assertEqual(report, before, "building the IR changed the CFG report")
        self.assertEqual(analysis_ir.ownership_parity(ir, report), [])
        self.assertEqual([(f["entry"], f["kind"]) for f in ir["functions"]],
                         [(0x1000, "callable"), (0x1020, "callable")])
        starts = [b["start"] for b in ir["blocks"]]
        self.assertEqual(starts, [0x1000, 0x100C, 0x1018, 0x1020])
        caller = ir["functions"][0]
        self.assertEqual(caller["calls"], [{"site": 0x1004, "target": 0x1020}])
        self.assertEqual(ir["functions"][1]["callers"], [{"caller": 0x1000, "site": 0x1004, "kind": "call"}])
        loop = next(b for b in ir["blocks"] if b["start"] == 0x100C)
        self.assertIn({"source": 0x1010, "target": 0x100C, "kind": "branch", "detail": "conditional-branch"},
                      loop["successors"])
        ret = next(b for b in ir["blocks"] if b["start"] == 0x1018)
        self.assertEqual(ret["successors"][0]["kind"], "return")
        slot = next(i for i in ir["instructions"] if i["address"] == 0x1008)
        self.assertEqual(slot["delay_slot_of"], 0x1004)

    def test_delay_slot_annulment_survives_the_ir_round_trip(self):
        slot_address = BASE + 0x14
        field = "delay_slot_annulled_when_not_taken"
        likely = CALL_LOOP_WORDS[:4] + (0x5485FFFE,) + CALL_LOOP_WORDS[5:]  # bnel a0, a1, 0x100c
        for words, annulled in ((CALL_LOOP_WORDS, False), (likely, True)):
            with self.subTest(annulled=annulled):
                report = self._report(words, f"annulled-{annulled}")
                report_slot = next(i for i in report["instructions"] if i["address"] == slot_address)
                self.assertIs(report_slot[field], annulled)

                ir = analysis_ir.load_ir(analysis_ir.canonical_json(analysis_ir.build_ir(report)))
                instructions = {i["address"]: i for i in ir["instructions"]}
                slot = instructions[slot_address]
                self.assertEqual(slot["delay_slot_of"], BASE + 0x10)
                self.assertIs(slot[field], annulled)
                self.assertIs(instructions[BASE + 0x10][field], False)
                self.assertEqual(analysis_ir.ownership_parity(ir, report), [])

                delay_line = "  delay slot of 0x00001010"
                if annulled:
                    delay_line += " (annulled when the branch is not taken)"
                self.assertIn(delay_line, analysis_ir.explain(ir, slot_address))

                # Existing v1 IR on disk omitted this field.
                del slot[field]
                legacy = analysis_ir.load_ir(analysis_ir.canonical_json(ir))
                self.assertIn("  delay slot of 0x00001010", analysis_ir.explain(legacy, slot_address))
                self.assertIn("annulment unknown", "\n".join(analysis_ir.pseudocode(legacy, BASE)))

    def test_codegen_report_ignores_ambient_title_spans(self):
        baseline = self._report(CALL_LOOP_WORDS, "clean-environment")
        with mock.patch.dict(os.environ, {"TITLE_EXTRA_SPANS": "0x2000,0x2008"}):
            contaminated = self._report(CALL_LOOP_WORDS, "ambient-span")
        self.assertEqual(contaminated, baseline)

    def test_parity_names_a_tampered_owner(self):
        report = self._report(CALL_LOOP_WORDS)
        ir = analysis_ir.build_ir(report)
        ir["instructions"][3]["owners"] = [0x1020]
        codes = {f["code"] for f in analysis_ir.ownership_parity(ir, report)}
        self.assertIn("instruction-owners", codes)
        ir = analysis_ir.build_ir(report)
        ir["functions"].pop()
        codes = {f["code"] for f in analysis_ir.ownership_parity(ir, report)}
        self.assertIn("function-missing", codes)

    def test_parity_checks_the_resume_owner(self):
        # The one-way tail in test_entry_frame_balance.DirectJumpAuditTests.
        words = (0x27BDFFE0, 0xAFBF001C, 0x08000404, NOP, 0x8FBF001C, 0x27BD0020, JR_RA, NOP)
        report = self._report(words)
        ir = analysis_ir.build_ir(report)
        resume = ir["functions"][1]
        self.assertEqual((resume["kind"], resume["owner"]), ("resume", BASE))
        self.assertEqual(analysis_ir.ownership_parity(ir, report), [])
        resume["owner"] = resume["entry"]
        self.assertIn({"code": "function-owner", "address": resume["entry"]},
                      analysis_ir.ownership_parity(ir, report))

    def test_parity_checks_each_functions_continuations(self):
        # The first instruction falls through to a second entry discovered by jal.
        report = self._report((0x24020005, JR_RA, NOP, jal(BASE + 4), NOP, JR_RA, NOP))
        ir = analysis_ir.build_ir(report)
        self.assertEqual(analysis_ir.ownership_parity(ir, report), [])
        first, second = ir["functions"][:2]
        second["continuations"].append(first["continuations"].pop())
        self.assertEqual(analysis_ir.ownership_parity(ir, report), [
            {"code": "function-continuations", "address": BASE},
            {"code": "function-continuations", "address": BASE + 4},
        ])

    def test_ownership_parity_indexes_blocks_in_one_pass(self):
        class CountingBlocks(list):
            def __init__(self, rows):
                super().__init__(rows)
                self.iterations = 0

            def __iter__(self):
                self.iterations += 1
                return super().__iter__()

        blocks = CountingBlocks([
            {"start": 0x1000, "owners": [0x1000]},
            {"start": 0x2000, "owners": [0x2000]},
        ])
        report = {
            "schema_version": analysis_ir.CFG_SCHEMA_VERSION,
            "emitted_ownership_map": {"regions": [
                {"start": 0x1000, "classification": "callable", "owners": [0x1000]},
                {"start": 0x2000, "classification": "resume", "owners": [0x1000]},
            ]},
            "instructions": [], "edges": [], "entries": [],
            "continuation_edges": [], "interior_entries": [],
        }
        ir = {
            "functions": [
                {"entry": 0x1000, "kind": "callable", "owner": 0x1000, "blocks": [0x1000], "continuations": []},
                {"entry": 0x2000, "kind": "resume", "owner": 0x1000, "blocks": [0x2000], "continuations": []},
            ],
            "blocks": blocks,
            "instructions": [], "continuations": [],
            "source": {"cfg_report_sha256": analysis_ir._sha256(report)},
        }

        self.assertEqual(analysis_ir.ownership_parity(ir, report), [])
        self.assertEqual(blocks.iterations, 1)

    def test_json_round_trip_is_stable(self):
        ir = analysis_ir.build_ir(self._report(CALL_LOOP_WORDS))
        text = analysis_ir.canonical_json(ir)
        self.assertEqual(analysis_ir.canonical_json(analysis_ir.load_ir(text)), text)
        with self.assertRaises(analysis_ir.IRError):
            analysis_ir.load_ir(json.dumps({"schema": "something-else"}))

    def test_a_report_without_codegen_ownership_is_refused(self):
        report = self._report(CALL_LOOP_WORDS)
        report.pop("emitted_ownership_map")
        with self.assertRaises(analysis_ir.IRError) as caught:
            analysis_ir.build_ir(report)
        self.assertEqual(caught.exception.code, "IR_REPORT_NO_OWNERSHIP_MAP")

    def test_register_effects(self):
        self.assertEqual(analysis_ir.gpr_effects(0x00851021),   # addu v0, a0, a1
                         {"known": True, "reads": [4, 5], "writes": [2], "memory": None})
        self.assertEqual(analysis_ir.gpr_effects(0x8C880004)["memory"], {"access": "load", "width": 4})
        self.assertEqual(analysis_ir.gpr_effects(0xA0880004)["memory"], {"access": "store", "width": 1})
        self.assertEqual(analysis_ir.gpr_effects(jal(0x2000))["writes"], [31])
        self.assertEqual(analysis_ir.gpr_effects(0x0085100A)["reads"], [2, 4, 5])  # movz keeps v0
        self.assertEqual(analysis_ir.gpr_effects(0x00000021)["writes"], [])        # writes r0
        self.assertFalse(analysis_ir.gpr_effects(0x70000000)["known"])            # SPECIAL2 halt

    def _annotations(self, rows):
        return analysis_ir.load_annotations({"schema": analysis_ir.ANNOTATION_SCHEMA, "annotations": rows})

    def test_annotations_never_change_the_ir(self):
        ir = analysis_ir.build_ir(self._report(CALL_LOOP_WORDS))
        before = analysis_ir.canonical_json(ir)
        rows = self._annotations([
            {"address": 0x1000, "kind": "function-start", "source": "ghidra", "evidence_class": "decompiler",
             "confidence": "high"},
            {"address": 0x100C, "kind": "function-start", "source": "ghidra", "evidence_class": "decompiler",
             "confidence": "low"},
            {"address": 0x1020, "kind": "not-function-start", "source": "trace", "evidence_class": "runtime",
             "confidence": "medium"},
            {"address": 0x1020, "kind": "function-name", "name": "get_five", "source": "manual",
             "evidence_class": "manual", "confidence": "medium"},
        ])
        result = analysis_ir.apply_annotations(ir, rows)
        self.assertEqual(analysis_ir.canonical_json(ir), before)
        self.assertEqual(result["counts"], {"agreements": 1, "advisories": 1, "disagreements": 2,
                                            "measured_disagreements": 1})
        interior = next(d for d in result["disagreements"] if d["annotation"]["address"] == 0x100C)
        self.assertEqual(interior["analyzer"], "interior of 0x00001000")
        self.assertEqual([f["entry"] for f in ir["functions"]], [0x1000, 0x1020])

    def test_function_name_annotations_require_nonempty_token_suffixes(self):
        ir = {
            "functions": [{"entry": 0x1000, "kind": "callable",
                           "symbol": "func_00001000", "unresolved_indirect": []}],
            "instructions": [],
            "xrefs": [],
        }
        base = {"address": 0x1000, "kind": "function-name", "source": "manual",
                "evidence_class": "manual", "confidence": "medium"}
        for name in ("", "   "):
            with self.subTest(name=name), self.assertRaises(analysis_ir.IRError):
                self._annotations([{**base, "name": name}])

        fragment = analysis_ir.apply_annotations(
            ir, self._annotations([{**base, "name": "8"}]))
        self.assertEqual(fragment["counts"]["agreements"], 0)
        self.assertEqual(fragment["counts"]["advisories"], 1)
        full_suffix = analysis_ir.apply_annotations(
            ir, self._annotations([{**base, "name": "00001000"}]))
        self.assertEqual(full_suffix["counts"]["agreements"], 1)

    def test_exported_annotations_round_trip_as_agreements(self):
        ir = analysis_ir.build_ir(self._report(CALL_LOOP_WORDS))
        exported = analysis_ir.export_annotations(ir)
        result = analysis_ir.apply_annotations(ir, analysis_ir.load_annotations(exported))
        self.assertEqual(result["counts"]["disagreements"], 0)
        self.assertEqual(result["counts"]["advisories"], 0)
        self.assertEqual(result["counts"]["agreements"], len(exported["annotations"]))

    def test_malformed_annotations_are_refused(self):
        for row in ({"address": -1, "kind": "function-start", "source": "x", "evidence_class": "manual",
                     "confidence": "low"},
                    {"address": 4, "kind": "rename", "source": "x", "evidence_class": "manual",
                     "confidence": "low"},
                    {"address": 4, "kind": "function-start", "source": "", "evidence_class": "manual",
                     "confidence": "low"},
                    {"address": 4, "kind": "function-start", "source": "x", "evidence_class": "oracle",
                     "confidence": "low"},
                    {"address": 4, "kind": "indirect-targets", "source": "x", "evidence_class": "manual",
                     "confidence": "low", "targets": []}):
            with self.assertRaises(analysis_ir.IRError):
                self._annotations([row])

    def test_explain_a_computed_tail_call(self):
        # f_00001000 ends in `jr $t9`: the analyzer leaves the target to the dispatcher.
        words = (0x3C190000, 0x37391020, 0x03200008, NOP, 0, 0, 0, 0, JR_RA, NOP)
        ir = analysis_ir.build_ir(self._report(words, "tail"))
        self.assertEqual(ir["functions"][0]["unresolved_indirect"], [0x1008])
        rows = self._annotations([{"address": 0x1008, "kind": "indirect-targets", "targets": [0x1020],
                                   "source": "manual", "evidence_class": "manual", "confidence": "high"}])
        result = analysis_ir.apply_annotations(ir, rows)
        self.assertEqual(result["counts"]["advisories"], 1)
        text = "\n".join(analysis_ir.explain(ir, 0x1008, result))
        self.assertIn("unresolved indirect transfer", text)
        self.assertIn("annotation (advisory): indirect-targets from manual", text)

    def test_explain_refuses_verdicts_from_another_ir(self):
        ir = analysis_ir.build_ir(self._report(CALL_LOOP_WORDS))
        notes = analysis_ir.export_annotations(ir)
        report = analysis_ir.apply_annotations(ir, analysis_ir.load_annotations(notes))
        other = analysis_ir.build_ir(self._report((JR_RA, NOP), "other"))
        with self.assertRaisesRegex(analysis_ir.IRError, "ANNOTATION_IR_MISMATCH"):
            analysis_ir.explain(other, BASE, report)

    def test_unknown_imports_do_not_borrow_a_signature(self):
        # The same NID in another library is not PSPSDK's sceDisplayWaitVblankStart.
        cfg = self._report(CALL_LOOP_WORDS)
        cfg["imports"] = [{"address": BASE, "library": "other", "nid": 0x984C27E7},
                          {"address": BASE + 8, "library": "sceDisplay", "nid": 0xDEADBEEF}]
        cfg["exports"] = [{"address": BASE, "nid": 42}]
        ir = analysis_ir.build_ir(cfg)
        self.assertEqual(ir["exports"], cfg["exports"])
        for row in ir["imports"]:
            self.assertIsNone(row["prototype"])
            self.assertEqual(row["confidence"], "unknown")
        context = decompme_export.gen_context_c(ir["imports"])
        self.assertNotIn("sceDisplayWaitVblankStart", context)
        self.assertEqual(context.count("unknown signature"), 2)

    def test_reviewed_constants_and_stack_variables_stay_advisory(self):
        ir = analysis_ir.build_ir(self._report((0x27BDFFF0, 0xAFA40004, JR_RA, NOP)))
        before = analysis_ir.canonical_json(ir)
        source = {"source": "manual review", "confidence": "medium", "evidence_class": "manual"}
        rows = [{**source, "address": BASE, "kind": "constant", "value": -16},
                {**source, "address": BASE + 4, "kind": "stack-variable", "offset": 4, "name": "saved"}]
        result = analysis_ir.apply_annotations(ir, self._annotations(rows))
        self.assertEqual([item["annotation"] for item in result["advisories"]], rows)
        self.assertEqual(analysis_ir.canonical_json(ir), before)
        with self.assertRaises(analysis_ir.IRError):
            self._annotations([{**rows[1], "offset": None}])

    def test_command_line_build_verify_and_explain(self):
        report = self._report(CALL_LOOP_WORDS)
        report_path = self.root / "report.json"
        report_path.write_text(json.dumps(report), encoding="utf-8")
        ir_path = self.root / "ir.json"
        run = lambda *args: subprocess.run([sys.executable, str(TOOLS / "analysis_ir.py"), *args],
                                           cwd=ROOT, capture_output=True, text=True, check=False)
        built = run("build", "--cfg-report", str(report_path), "--out", str(ir_path))
        self.assertEqual(built.returncode, 0, built.stderr)
        self.assertIn("ANALYSIS_IR functions=2", built.stderr)
        verified = run("verify", "--ir", str(ir_path), "--cfg-report", str(report_path))
        self.assertEqual(verified.returncode, 0, verified.stdout)
        self.assertIn("ANALYSIS_IR_PARITY PASS", verified.stdout)
        explained = run("explain", "--ir", str(ir_path), "0x1020")
        self.assertIn("reached from 0x00001004 by call (jal)", explained.stdout)

        view = run("pseudocode", "--ir", str(ir_path), "0x1000")
        self.assertEqual(view.returncode, 0, view.stderr)
        self.assertIn("Advisory", view.stdout)
        self.assertIn("r29 = r29 - 16", view.stdout)
        self.assertIn("call 0x00001020", view.stdout)
        self.assertIn("if r4 != r5", view.stdout)
        self.assertNotIn("r2 = 5", view.stdout)  # another owner
        self.assertEqual(run("pseudocode", "--ir", str(ir_path), "0x1004").returncode, 2)

    def test_pseudocode_keeps_delay_slots_and_unknowns(self):
        # MIPS32 Instruction Set, BEQL, LW and JR. A computed jump has no known target.
        words = (0x50850002, 0x8FA20004, 0x70000000, 0x03200008, NOP)
        ir = analysis_ir.build_ir(self._report(words))
        before = analysis_ir.canonical_json(ir)
        view = "\n".join(analysis_ir.pseudocode(ir, BASE))
        self.assertIn("taken only", view)
        self.assertIn("r2 = load32(r29 + 4)", view)
        self.assertIn("unknown", view)
        self.assertIn("unresolved-indirect", view)
        self.assertEqual(analysis_ir.canonical_json(ir), before)

    def test_pseudocode_shows_the_condition_of_every_conditional_branch(self):
        # MIPS32: BEQ, BNE, BLEZ, BGTZ, BLTZ, BGEZ, their likely forms and BC1T go to the first
        # return, BLTZAL calls the second one.
        branches = ((0x10850000, "if r4 == r5 goto"), (0x14850000, "if r4 != r5 goto"),
                    (0x50850000, "if r4 == r5 goto"), (0x54850000, "if r4 != r5 goto"),
                    (0x18800000, "if r4 <= 0 goto"), (0x1C800000, "if r4 > 0 goto"),
                    (0x04800000, "if r4 < 0 goto"), (0x04810000, "if r4 >= 0 goto"),
                    (0x58800000, "if r4 <= 0 goto"), (0x5C800000, "if r4 > 0 goto"),
                    (0x04820000, "if r4 < 0 goto"), (0x04830000, "if r4 >= 0 goto"),
                    (0x45010000, "if unknown condition (0x45010003) goto"),
                    (0x04900000, "if r4 < 0 call"))
        first = 2 * len(branches)
        words = []
        for i, (word, text) in enumerate(branches):
            target = first + (2 if text.endswith("call") else 0)
            words += [word | (target - 2 * i - 1), NOP]
        view = analysis_ir.pseudocode(
            analysis_ir.build_ir(self._report((*words, JR_RA, NOP, JR_RA, NOP))), BASE)
        for i, (_, text) in enumerate(branches):
            target = BASE + 4 * (first + (2 if text.endswith("call") else 0))
            with self.subTest(branch=i):
                self.assertIn(f"0x{BASE + 8 * i:08x}  {text} 0x{target:08x}", view)


# Single-image ladder workloads. ladder-gap leaves a deliberate hole, ladder-title2-negative is a
# refusal fixture and ladder-overlay places three more images at run time: none is one module.
LADDER_MODULES = ("ladder-zero", "ladder-reloc", "ladder-sched", "ladder-fpu", "ladder-fs",
                  "ladder-title2")


def _run_tool(*args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, *args], cwd=ROOT, capture_output=True, text=True,
                          env=env, check=False)


class Module(NamedTuple):
    """One source-owned guest module and the codegen arguments its own build uses."""

    name: str
    elf: Path
    base: int
    codegen_args: tuple[str, ...]


def _codegen_outputs(out_dir: Path) -> dict[str, bytes]:
    """Every file codegen wrote under `out_dir`, by relative path."""
    return {path.relative_to(out_dir).as_posix(): path.read_bytes()
            for path in sorted(out_dir.rglob("*")) if path.is_file()}


class AnalysisIrModuleGateTests(unittest.TestCase):
    _showcase_dir: tempfile.TemporaryDirectory | None = None
    _showcase_modules: tuple[Module, ...] | None = None
    _showcase_missing: str | None = None

    @classmethod
    def tearDownClass(cls) -> None:
        if cls._showcase_dir is not None:
            cls._showcase_dir.cleanup()
            cls._showcase_dir = None

    def _ladder_module(self, workload: str, root: Path) -> Module:
        fixture = root / "fixture"
        self.assertEqual(ladder.generate(fixture, workload), 0, workload)
        return Module(workload, fixture / "guest.prx", ladder.PLANS[workload].base,
                      ("--funcs-per-chunk=2",))

    def _cosim_module(self, root: Path) -> Module:
        fixture = root / "fixture"
        made = _run_tool(str(COSIM_GENERATOR), "generate", "--out-dir", str(fixture))
        self.assertEqual(made.returncode, 0, f"cosim: generate {made.stdout}{made.stderr}")
        return Module("cosim", fixture / "guest.prx", COSIM_BASE, COSIM_CODEGEN_ARGS)

    def _modules(self, root: Path) -> list[Module]:
        """The ladder's single-image modules and the cosimulation guest, each in its own folder."""
        modules = [self._ladder_module(workload, root / workload) for workload in LADDER_MODULES]
        modules.append(self._cosim_module(root / "cosim"))
        return modules

    @classmethod
    def _showcase(cls) -> tuple[Module, ...]:
        """The showcase titles' PSPDEV PRXs, built once; NOT_RUN without PSPDEV."""
        if cls._showcase_modules is None and cls._showcase_missing is None:
            try:
                showcase._check_pspdev()
            except (showcase.ShowcaseError, OSError) as missing:
                cls._showcase_missing = f"NOT_RUN: the showcase PRXs need PSPDEV: {missing}"
            else:
                if not showcase.DEMOS:
                    raise AssertionError("the showcase registry contains no demos to build")
                cls._showcase_dir = tempfile.TemporaryDirectory()
                built = []
                for demo in showcase.DEMOS:
                    prx = showcase._build_prx(demo, Path(cls._showcase_dir.name) / str(demo["id"]))
                    manifest = json.loads((ROOT / str(demo["manifest"])).read_text(encoding="utf-8"))
                    # tools/title_codegen_plan.py: the manifest's base and the default chunk size.
                    built.append(Module(str(demo["id"]), prx, int(manifest["executable"]["base"]),
                                        ("--funcs-per-chunk=2000",)))
                cls._showcase_modules = tuple(built)
        if cls._showcase_missing is not None:
            if os.environ.get(SHOWCASE_REQUIRED) == "1":
                raise AssertionError(f"{SHOWCASE_REQUIRED}=1: {cls._showcase_missing}")
            raise unittest.SkipTest(cls._showcase_missing)
        assert cls._showcase_modules is not None
        return cls._showcase_modules

    def _codegen(self, module: Module, out_dir: Path, *extra: str) -> None:
        out_dir.mkdir(parents=True)
        gen = _run_tool(str(TOOLS / "codegen.py"), str(module.elf), str(out_dir / "out.c"),
                        f"--base={module.base:#x}", "--profile=none", *module.codegen_args,
                        *extra, env=_clean_codegen_env())
        self.assertEqual(gen.returncode, 0, f"{module.name}: codegen {gen.stdout}{gen.stderr}")

    def _chain(self, module: Module, root: Path) -> tuple[Path, Path]:
        """Run codegen with --cfg-report and build the IR; return both paths."""
        report = root / "cfg.json"
        self._codegen(module, root / "with-report", f"--cfg-report={report}")
        ir_path = root / "ir.json"
        built = _run_tool(str(TOOLS / "analysis_ir.py"), "build", "--cfg-report", str(report),
                          "--out", str(ir_path))
        self.assertEqual(built.returncode, 0, f"{module.name}: build {built.stderr}")
        return report, ir_path

    def _verify_passes(self, module: Module, root: Path) -> None:
        report, ir_path = self._chain(module, root)
        before = hashlib.sha256(report.read_bytes()).hexdigest()
        verified = _run_tool(str(TOOLS / "analysis_ir.py"), "verify", "--ir", str(ir_path),
                             "--cfg-report", str(report))
        self.assertEqual(verified.returncode, 0, f"{module.name}: {verified.stdout}")
        self.assertIn("ANALYSIS_IR_PARITY PASS findings=0", verified.stdout)
        self.assertEqual(hashlib.sha256(report.read_bytes()).hexdigest(), before,
                         "verify changed the CFG report")
        # A pass over an empty IR would prove nothing.
        summary = analysis_ir.load_ir(ir_path.read_text(encoding="utf-8"))["summary"]
        self.assertGreaterEqual(summary["functions"], 1, module.name)
        self.assertGreaterEqual(summary["blocks"], summary["functions"], module.name)
        self.assertGreater(summary["instructions"], 0, module.name)

    def _codegen_unchanged(self, module: Module, root: Path) -> None:
        self._codegen(module, root / "without-report")
        report, ir_path = self._chain(module, root)
        verified = _run_tool(str(TOOLS / "analysis_ir.py"), "verify", "--ir", str(ir_path),
                             "--cfg-report", str(report))
        self.assertEqual(verified.returncode, 0, f"{module.name}: {verified.stdout}")
        plain = _codegen_outputs(root / "without-report")
        analysed = _codegen_outputs(root / "with-report")
        self.assertIn("out.c", plain, module.name)
        self.assertEqual(sorted(analysed), sorted(plain),
                         f"{module.name}: --cfg-report changed the files codegen writes")
        for name, data in plain.items():
            self.assertEqual(hashlib.sha256(analysed[name]).hexdigest(),
                             hashlib.sha256(data).hexdigest(),
                             f"{module.name}: {name} differs with the analysis output")

    def test_verify_passes_on_every_source_owned_module(self):
        with tempfile.TemporaryDirectory() as tmp:
            for module in self._modules(Path(tmp) / "modules"):
                with self.subTest(module=module.name):
                    self._verify_passes(module, Path(tmp) / "runs" / module.name)

    def test_verify_passes_on_the_showcase_titles(self):
        for module in self._showcase():
            with self.subTest(module=module.name), tempfile.TemporaryDirectory() as tmp:
                self._verify_passes(module, Path(tmp))

    def test_module_imports_match_the_export_bundle(self):
        # PSPSDK src/user/IoFileMgrForUser.S and pspiofilemgr.h at the project lock.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            module = self._ladder_module("ladder-fs", root)
            _, path = self._chain(module, root)
            ir = analysis_ir.load_ir(path.read_text())
            bundle = root / "bundle"
            meta = decompme_export.export_function(str(module.elf), module.base + ladder.L5_ENTRY_OFF,
                                                  module.base, bundle, "entry", with_cfg=True)
            context = (bundle / "context.c").read_text()
            self.assertIn("int sceIoRead(int, void *, unsigned int);", context)
            self.assertEqual(meta["imports"], ir["imports"])
            self.assertEqual(json.loads((bundle / "cfg.json").read_text())["imports"], ir["imports"])
            self.assertEqual([r["nid"] for r in ir["imports"]], [0x109F50BC, 0x6A638D83, 0x810C4BC3])
            read = ir["imports"][1]
            self.assertIn(read["address"], {r["target"] for r in ir["xrefs"]})
            lock = json.loads((ROOT / "assets/upstream/pspdev.lock.json").read_text())
            self.assertIn(lock["components"]["pspsdk"]["commit"], read["source"])
            self.assertEqual(read["confidence"], "high")
            self.assertIn(read["prototype"], context)
            self.assertIn(read["prototype"], "\n".join(analysis_ir.explain(ir, read["address"])))

    def test_analysis_output_leaves_the_generated_c_unchanged(self):
        with tempfile.TemporaryDirectory() as tmp:
            for module in self._modules(Path(tmp) / "modules"):
                with self.subTest(module=module.name):
                    self._codegen_unchanged(module, Path(tmp) / "runs" / module.name)

    def test_analysis_output_leaves_the_showcase_c_unchanged(self):
        for module in self._showcase():
            with self.subTest(module=module.name), tempfile.TemporaryDirectory() as tmp:
                self._codegen_unchanged(module, Path(tmp))

    def test_verify_fails_when_a_module_ir_is_wrong(self):
        with tempfile.TemporaryDirectory() as tmp:
            module = self._ladder_module("ladder-sched", Path(tmp) / "module")
            report, ir_path = self._chain(module, Path(tmp))
            ir = json.loads(ir_path.read_text(encoding="utf-8"))
            owned = next(i for i in ir["instructions"] if i["owners"])
            owned["owners"] = [0xFFFFFFF0]
            ir["functions"].pop()
            ir_path.write_text(json.dumps(ir), encoding="utf-8")
            verified = _run_tool(str(TOOLS / "analysis_ir.py"), "verify", "--ir", str(ir_path),
                                 "--cfg-report", str(report))
            self.assertEqual(verified.returncode, 1, verified.stdout)
            self.assertIn("ANALYSIS_IR_PARITY FAIL", verified.stdout)
            self.assertIn("instruction-owners", verified.stdout)
            self.assertIn("function-missing", verified.stdout)


class ShowcaseRequirementTests(unittest.TestCase):
    """The hosted PSPDEV step sets SHOWCASE_REQUIRED: there a missing PSPDEV is a failure."""

    def _showcase_without_pspdev(self, environment: dict[str, str]):
        gate = AnalysisIrModuleGateTests
        with mock.patch.object(gate, "_showcase_modules", None), \
                mock.patch.object(gate, "_showcase_missing", None), \
                mock.patch.object(gate, "_showcase_dir", None), \
                mock.patch.object(showcase, "_check_pspdev",
                                  side_effect=showcase.ShowcaseError("synthetic: no PSPDEV")), \
                mock.patch.dict(os.environ, environment):
            gate._showcase()

    def test_missing_pspdev_is_not_run_by_default(self):
        with mock.patch.dict(os.environ):
            os.environ.pop(SHOWCASE_REQUIRED, None)
            with self.assertRaisesRegex(unittest.SkipTest, "^NOT_RUN: the showcase PRXs need PSPDEV"):
                self._showcase_without_pspdev({})

    def test_missing_pspdev_fails_where_the_showcase_is_required(self):
        try:
            with self.assertRaisesRegex(AssertionError, f"{SHOWCASE_REQUIRED}=1: NOT_RUN"):
                self._showcase_without_pspdev({SHOWCASE_REQUIRED: "1"})
        except unittest.SkipTest as skipped:
            self.fail(f"the required showcase gate was skipped: {skipped}")


if __name__ == "__main__":
    unittest.main()
