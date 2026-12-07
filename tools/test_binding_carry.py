# SPDX-License-Identifier: GPL-3.0-or-later

"""Carrying runtime bindings to another revision by masked-code matching (#1847).

Every module here is synthetic and source-owned: two "revisions" of one small program
are assembled from word lists, laid out at different addresses, and analysed by the real
``codegen.py --cfg-report``. The second revision inserts and reorders functions,
changes one body, drops one function and adds an ambiguous decoy, which is what a title
update does to a real executable.
"""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
sys.path.insert(0, str(TOOLS))

import binding_carry  # noqa: E402
import title_manifest  # noqa: E402
from test_analysis_ir import BASE, JR_RA, NOP, jal, write_elf  # noqa: E402

LUI_A0 = 0x3C040880      # lui a0, 0x0880
ADDIU_A0 = 0x24841234    # addiu a0, a0, 0x1234
LW_GP = 0x8F820010       # lw v0, 0x10(gp)


def body(seed: int, length: int = 10) -> list:
    """A leaf function whose words depend on ``seed`` and nothing else."""
    words = [0x24020000 | ((seed * 16 + index) & 0xFFFF) for index in range(length)]
    return words + [JR_RA, NOP]


def address_user(high: int, low: int, gp_offset: int) -> list:
    """A body that forms an address (lui/addiu) and reads a $gp slot: both must be masked."""
    return [0x3C040000 | high, 0x24840000 | low, 0x8F820000 | gp_offset] + body(40)


# Revision A: U1 (address user), H1 and H2 (identical helpers), U2, U3, EDIT, GONE.
REVISION_A = {
    "main": ["call:U1", "call:H1", "call:U2", "call:H2", "call:U3", "call:EDIT", "call:GONE", JR_RA, NOP],
    "U1": address_user(0x0880, 0x1234, 0x0010),
    "H1": body(7, 6),
    "U2": body(2),
    "H2": body(7, 6),
    "U3": body(3),
    "EDIT": body(4, 14),
    "GONE": body(5),
}
EDITED = body(4, 14)
EDITED[11] = 0x24020999   # one word of the body changes

# Revision B: new functions in between, a different order, U1's address and $gp offset
# differ, H1/H2 swap places relative to their neighbours, EDIT changed, GONE removed.
REVISION_B = {
    "main": ["call:U2", "call:H2", "call:U3", "call:INSERTED", "call:FILLER", "call:U1", "call:H1", "call:EDIT",
             JR_RA, NOP],
    "INSERTED": body(90),
    "U2": body(2),
    "H2": body(7, 6),
    "U3": body(3),
    "FILLER": body(91),
    "U1": address_user(0x0890, 0x5678, 0x0020),
    "H1": body(7, 6),
    "EDIT": EDITED,
}


def layout(functions: dict, base: int = BASE) -> tuple[list, dict]:
    """Words of the whole image and each function's address."""
    addresses, cursor = {}, base
    for name, words in functions.items():
        addresses[name] = cursor
        cursor += len(words) * 4
    image = []
    for words in functions.values():
        for word in words:
            image.append(jal(addresses[word[5:]]) if isinstance(word, str) else word)
    return image, addresses


class Fixture:
    def __init__(self, root: Path):
        self.root = root

    def analyse(self, name: str, functions: dict) -> tuple[Path, dict]:
        image, addresses = layout(functions)
        elf = self.root / f"{name}.elf"
        write_elf(elf, image)
        out = self.root / name
        out.mkdir()
        report = out / "cfg.json"
        proc = subprocess.run(
            [sys.executable, str(TOOLS / "codegen.py"), str(elf), str(out / "out.c"), "--base=0",
             "--profile=none", "--funcs-per-chunk=2000", f"--cfg-report={report}"],
            cwd=ROOT, capture_output=True, text=True, check=False)
        if proc.returncode:
            raise AssertionError(proc.stdout + proc.stderr)
        return report, addresses


class Revisions:
    """Analyses both revisions once per test class."""

    _tmp: tempfile.TemporaryDirectory
    root: Path
    old_cfg: Path
    new_cfg: Path
    old: dict[str, int]
    new: dict[str, int]

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory()
        cls.root = Path(cls._tmp.name)
        fixture = Fixture(cls.root)
        cls.old_cfg, cls.old = fixture.analyse("a", REVISION_A)
        cls.new_cfg, cls.new = fixture.analyse("b", REVISION_B)

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()


class CarryTests(Revisions, unittest.TestCase):
    def matcher(self, old_cfg=None, new_cfg=None) -> binding_carry.Matcher:
        old = binding_carry.load_module(old_cfg or self.old_cfg, None)
        new = binding_carry.load_module(new_cfg or self.new_cfg, None)
        matcher = binding_carry.Matcher(old, new, binding_carry.FUZZY_MIN_SIMILARITY, binding_carry.FUZZY_MARGIN)
        matcher.run()
        return matcher

    def test_addresses_really_moved(self):
        self.assertNotEqual(self.old["U1"], self.new["U1"])
        self.assertNotEqual(self.old["U2"], self.new["U2"])

    def test_exact_matches_ignore_relocated_addresses_and_gp_offsets(self):
        matcher = self.matcher()
        for name in ("U1", "U2", "U3"):
            status = matcher.status(self.old[name])
            self.assertEqual(status["status"], "exact", name)
            self.assertEqual(status["new"], self.new[name], name)

    def test_identical_helpers_are_told_apart_by_their_neighbours(self):
        matcher = self.matcher()
        self.assertEqual(matcher.status(self.old["H1"]), {"status": "neighbour", "new": self.new["H1"],
                                                          "similarity": 1.0})
        self.assertEqual(matcher.status(self.old["H2"])["new"], self.new["H2"])
        self.assertEqual(matcher.status(self.old["H2"])["status"], "neighbour")

    def test_edited_function_is_fuzzy_with_its_similarity(self):
        status = self.matcher().status(self.old["EDIT"])
        self.assertEqual(status["status"], "fuzzy")
        self.assertEqual(status["new"], self.new["EDIT"])
        self.assertGreaterEqual(status["similarity"], 0.75)
        self.assertLess(status["similarity"], 1.0)

    def test_deleted_function_is_unmatched_with_its_closest_candidate(self):
        status = self.matcher().status(self.old["GONE"])
        self.assertEqual(status["status"], "unmatched")
        self.assertIn("closest", status)
        self.assertLess(status["similarity"], 0.75)

    def test_a_masked_constant_that_is_not_an_address_still_distinguishes_functions(self):
        # U2 and U3 differ only in an immediate that is not a relocation, so they never merge.
        matcher = self.matcher()
        self.assertNotEqual(matcher.status(self.old["U2"])["new"], matcher.status(self.old["U3"])["new"])


class MaskingTests(unittest.TestCase):
    @staticmethod
    def tokens(words: list) -> list:
        module = object.__new__(binding_carry.Module)
        module.imports = {}
        module.function = {BASE: {"entry": BASE, "addresses": [BASE + 4 * i for i in range(len(words))],
                                  "words": words, "calls": []}}
        tokens: list = module._tokens(BASE)
        return tokens

    def test_vfpu_compute_words_keep_their_low_bits_when_bits_21_to_25_read_as_gp(self):
        # vfim S000, <half float>: op 0x37 with bits 23-25 = 111 and vt's top bits 00, so bits 21-25
        # read as 28 ($gp). The low 16 bits are the immediate, not an offset, so they must stay.
        one, two = 0xDF803C00, 0xDF804000
        self.assertEqual((one >> 21) & 31, binding_carry.GP)
        self.assertNotEqual(self.tokens([one, JR_RA, NOP]), self.tokens([two, JR_RA, NOP]))
        for op in (0x34, 0x37, 0x3C, 0x3F):
            word = (op << 26) | (binding_carry.GP << 21) | 0x1234
            with self.subTest(op=hex(op)):
                self.assertEqual(self.tokens([word])[0], ("w", word))

    def test_gp_relative_loads_and_stores_still_drop_their_offset(self):
        for word in (LW_GP, 0xAF820010, 0xDB800010, 0xFB800010):  # lw, sw, lv.q, sv.q off $gp
            with self.subTest(word=hex(word)):
                self.assertEqual(self.tokens([word])[0], ("addr", word >> 16))
        self.assertEqual(self.tokens([LUI_A0, ADDIU_A0])[1], ("addr", ADDIU_A0 >> 16))

    def test_vfpu_branch_leaving_function_matches_exact_across_layout_shift(self):
        # bvt 0 targeting an address outside the function: when the function shifts by 0x40
        # relative to that target, the raw PC-relative offset changes, so the branch must be
        # masked as b-out and keep an exact match.
        target = BASE + 0x100

        def bvt_to(site: int, dest: int) -> int:
            offset = ((dest - (site + 4)) >> 2) & 0xFFFF
            return (0x12 << 26) | (0x08 << 21) | (0x01 << 16) | offset

        def make_ir(entry: int) -> dict:
            words = [bvt_to(entry, target), NOP] + body(11, 8)
            return {
                "schema": binding_carry.analysis_ir.IR_SCHEMA,
                "functions": [{"kind": "callable", "entry": entry, "calls": [], "tail_calls": []}],
                "instructions": [
                    {"address": entry + 4 * index, "word": word, "owners": [entry]}
                    for index, word in enumerate(words)
                ],
            }

        old_entry = BASE
        new_entry = BASE + 0x40
        matcher = binding_carry.Matcher(
            binding_carry.Module(make_ir(old_entry)),
            binding_carry.Module(make_ir(new_entry)),
            binding_carry.FUZZY_MIN_SIMILARITY,
            binding_carry.FUZZY_MARGIN,
        )
        matcher.run()
        self.assertEqual(
            matcher.status(old_entry),
            {"status": "exact", "new": new_entry, "similarity": 1.0},
        )

    def test_blez_with_nonzero_rt_does_not_tokenize_as_a_branch(self):
        # op 6 (blez) is only a branch when rt == 0 (matching analyze.branch_target).
        non_branch = (0x06 << 26) | (4 << 21) | (1 << 16) | 0x0040
        self.assertEqual(self.tokens([non_branch, NOP, JR_RA, NOP])[0], ("w", non_branch))
        valid_blez = (0x06 << 26) | (4 << 21) | (0 << 16) | 0x0040
        self.assertEqual(self.tokens([valid_blez, NOP, JR_RA, NOP])[0], ("b-out", valid_blez & 0xFFFF0000))


class ManifestTests(Revisions, unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        old = cls.old
        bindings = {
            "schema_version": 1,
            "fallback_entry": old["U1"],
            "worker_thread_entry": old["EDIT"],
            "launcher_thread_entry": old["GONE"],
        }
        manifest = json.loads((ROOT / "assets/titles/display-smoke.json").read_text(encoding="utf-8"))
        manifest["runtime_bindings"] = bindings
        cls.bindings = bindings
        cls.manifest_path = cls.root / "title.json"
        cls.manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")

    def args(self, **overrides):
        values = dict(old_cfg=str(self.old_cfg), new_cfg=str(self.new_cfg), manifest=str(self.manifest_path),
                      old_imports=None, new_imports=None, accept_fuzzy=False,
                      min_similarity=binding_carry.FUZZY_MIN_SIMILARITY, margin=binding_carry.FUZZY_MARGIN,
                      out_bindings=None, report=None)
        values.update(overrides)
        return type("Args", (), values)()

    def rows(self, report):
        return {row["name"]: row for row in report["bindings"]}

    def test_only_exact_class_matches_are_written_without_accept_fuzzy(self):
        code, report = binding_carry.run(self.args())
        rows = self.rows(report)
        self.assertEqual(rows["fallback_entry"]["new"], self.new["U1"])
        self.assertEqual(rows["worker_thread_entry"]["status"], "fuzzy")
        self.assertEqual(rows["launcher_thread_entry"]["status"], "unmatched")
        proposal = report["proposed_runtime_bindings"]
        self.assertEqual(proposal["fallback_entry"], self.new["U1"])
        self.assertNotIn("worker_thread_entry", proposal)
        self.assertNotIn("launcher_thread_entry", proposal)
        self.assertEqual(code, 1, "an uncarried binding must make the run fail loudly")
        title_manifest.validate_runtime_bindings(proposal, "$.runtime_bindings")

    def test_accept_fuzzy_writes_the_fuzzy_match_but_never_the_unmatched_one(self):
        _, report = binding_carry.run(self.args(accept_fuzzy=True))
        proposal = report["proposed_runtime_bindings"]
        self.assertEqual(proposal["worker_thread_entry"], self.new["EDIT"])
        self.assertNotIn("launcher_thread_entry", proposal)

    def neighbour_manifest(self):
        """The same manifest with its fallback entry at H1, which only its neighbours identify."""
        manifest = json.loads(self.manifest_path.read_text(encoding="utf-8"))
        manifest["runtime_bindings"] = dict(self.bindings, fallback_entry=self.old["H1"])
        path = self.root / "title-neighbour.json"
        path.write_text(json.dumps(manifest), encoding="utf-8")
        return path

    def test_a_neighbour_match_is_written_without_accept_fuzzy(self):
        _, report = binding_carry.run(self.args(manifest=str(self.neighbour_manifest())))
        self.assertEqual(self.rows(report)["fallback_entry"]["status"], "neighbour")
        self.assertEqual(report["proposed_runtime_bindings"]["fallback_entry"], self.new["H1"])

    def test_an_interior_address_is_carried_only_where_the_code_lines_up(self):
        matcher = binding_carry.Matcher(binding_carry.load_module(self.old_cfg, None),
                                        binding_carry.load_module(self.new_cfg, None), 0.75, 0.05)
        matcher.run()
        inside_edit_before_change = self.old["EDIT"] + 8
        edited_word = self.old["EDIT"] + 11 * 4
        rows = binding_carry.carry_sites(matcher, [
            {"name": "before", "address": inside_edit_before_change},
            {"name": "edited", "address": edited_word},
            {"name": "nowhere", "address": 0x20000000}])
        by_name = {row["name"]: row for row in rows}
        self.assertEqual(by_name["before"]["status"], "fuzzy")
        self.assertEqual(by_name["before"]["new"], self.new["EDIT"] + 8)
        self.assertEqual(by_name["edited"]["status"], "unmatched")
        self.assertEqual(by_name["nowhere"]["status"], "unmatched")

    def test_the_manifest_is_never_rewritten_and_the_cli_reports_exit_codes(self):
        before = hashlib.sha256(self.manifest_path.read_bytes()).hexdigest()
        out = self.root / "out.json"
        report = self.root / "report.json"
        argv = ["--old-cfg", str(self.old_cfg), "--new-cfg", str(self.new_cfg), "--manifest", str(self.manifest_path),
                "--out-bindings", str(out), "--report", str(report)]
        with contextlib.redirect_stderr(io.StringIO()) as stderr:
            code = binding_carry.main(argv)
        self.assertEqual(code, 1)
        self.assertEqual(hashlib.sha256(self.manifest_path.read_bytes()).hexdigest(), before)
        self.assertEqual(json.loads(out.read_text(encoding="utf-8"))["fallback_entry"], self.new["U1"])
        self.assertEqual(json.loads(report.read_text(encoding="utf-8"))["private"], True)
        for token in ("EXACT", "FUZZY", "UNMATCHED", "CHECK BY HAND", "CARRY_INCOMPLETE"):
            self.assertIn(token, stderr.getvalue())
        with contextlib.redirect_stderr(io.StringIO()) as stderr:
            binding_carry.main(["--old-cfg", str(self.old_cfg), "--new-cfg", str(self.new_cfg),
                                "--manifest", str(self.neighbour_manifest())])
        self.assertIn("NEIGHBOUR", stderr.getvalue())
        with contextlib.redirect_stderr(io.StringIO()) as stderr:
            self.assertEqual(binding_carry.main(["--old-cfg", "nope.json", "--new-cfg", str(self.new_cfg),
                                                 "--manifest", str(self.manifest_path)]), 2)
        self.assertIn("CARRY_INPUT", stderr.getvalue())


class RefusalTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.fixture = Fixture(Path(self._tmp.name))

    def match(self, old_functions, new_functions):
        old_cfg, old = self.fixture.analyse("o", old_functions)
        new_cfg, new = self.fixture.analyse("n", new_functions)
        matcher = binding_carry.Matcher(binding_carry.load_module(old_cfg, None),
                                        binding_carry.load_module(new_cfg, None), 0.75, 0.05)
        matcher.run()
        return matcher, old, new

    def test_a_decoy_that_neighbours_cannot_separate_is_ambiguous_and_never_guessed(self):
        old = {"main": ["call:X", "call:D", JR_RA, NOP], "X": body(1), "D": body(2)}
        new = {"main": ["call:X", "call:D", "call:D2", JR_RA, NOP], "X": body(1), "D": body(2), "D2": body(2)}
        matcher, old_a, new_a = self.match(old, new)
        status = matcher.status(old_a["D"])
        self.assertEqual(status["status"], "ambiguous")
        self.assertEqual(status["candidates"], sorted([new_a["D"], new_a["D2"]]))
        self.assertNotIn(old_a["D"], matcher.match)

    def test_a_copy_left_alone_by_its_neighbours_lists_only_the_copy_still_free(self):
        # H1 and H2 share code. H1's neighbours X and Z pick H1 -> H1n; H2's never agree, so the
        # one-to-one pair left over stays refused, naming only H2n and never the taken H1n.
        old = {"main": ["call:X", "call:H1", "call:Z", "call:H2", JR_RA, NOP],
               "X": body(1), "H1": body(7, 6), "Z": body(3), "H2": body(7, 6)}
        new = {"main": ["call:H2", "call:X", "call:H1", "call:Z", JR_RA, NOP],
               "H2": body(7, 6), "X": body(1), "H1": body(7, 6), "Z": body(3)}
        matcher, old_a, new_a = self.match(old, new)
        self.assertEqual(matcher.status(old_a["H1"])["status"], "neighbour")
        self.assertEqual(matcher.match[old_a["H1"]], new_a["H1"])
        status = matcher.status(old_a["H2"])
        self.assertEqual(status["status"], "ambiguous")
        self.assertEqual(status["candidates"], [new_a["H2"]])
        self.assertNotIn(old_a["H2"], matcher.match)

    def test_a_copy_whose_every_new_copy_is_taken_names_no_taken_candidate(self):
        old = {"main": ["call:X", "call:H1", "call:Z", "call:H2", "call:Y", "call:H3", JR_RA, NOP],
               "X": body(1), "H1": body(7, 6), "Z": body(3), "H2": body(7, 6), "Y": body(4), "H3": body(7, 6)}
        new = {"main": ["call:X", "call:H1", "call:Z", "call:H2", "call:Y", JR_RA, NOP],
               "X": body(1), "H1": body(7, 6), "Z": body(3), "H2": body(7, 6), "Y": body(4)}
        matcher, old_a, new_a = self.match(old, new)
        self.assertEqual(matcher.match[old_a["H1"]], new_a["H1"])
        self.assertEqual(matcher.match[old_a["H2"]], new_a["H2"])
        status = matcher.status(old_a["H3"])
        self.assertEqual(status["status"], "unmatched")
        self.assertNotIn("candidates", status)
        self.assertNotIn(old_a["H3"], matcher.match)

    def test_neighbour_tie_break_scales_to_hundreds_of_identical_stubs(self):
        # 200 identical two-word stubs among 10,000 distinct functions, every stub told apart by its
        # neighbours. Scanning every entry per scored pair took about 13 s here; bisection takes well
        # under one, so a 5 s budget fails only when the work is quadratic in the entry count again.
        def ir(gap: int) -> dict:
            instructions, functions, address = [], [], BASE
            for index in range(10_000):
                bodies = [[0x34030000 | (index >> 14), 0x34040000 | (index & 0x3FFF), JR_RA, NOP]]
                if index % 50 == 0:
                    bodies.append([JR_RA, 0x24020000])
                for words in bodies:
                    functions.append({"kind": "callable", "entry": address, "calls": [], "tail_calls": []})
                    for word in words:
                        instructions.append({"address": address, "word": word, "owners": [functions[-1]["entry"]]})
                        address += 4
                    address += gap
            return {"schema": binding_carry.analysis_ir.IR_SCHEMA, "instructions": instructions,
                    "functions": functions}
        old_module, new_module = binding_carry.Module(ir(0)), binding_carry.Module(ir(4))
        matcher = binding_carry.Matcher(old_module, new_module, 0.75, 0.05)
        started = time.perf_counter()
        matcher.run()
        elapsed = time.perf_counter() - started
        stubs = [entry for entry in old_module.entries if len(old_module.function[entry]["words"]) == 2]
        self.assertEqual(len(stubs), 200)
        self.assertEqual({matcher.method[entry] for entry in stubs}, {"neighbour"})
        self.assertEqual([old_module.entries.index(entry) for entry in stubs],
                         [new_module.entries.index(matcher.match[entry]) for entry in stubs])
        self.assertLess(elapsed, 5.0)

    def test_a_vote_from_exact_callers_carries_a_function_too_changed_to_match_fuzzily(self):
        changed = body(6, 12)
        for index in (1, 3, 5, 7, 9):
            changed[index] = 0x24030000 | index
        old = {"main": ["call:F", JR_RA, NOP], "F": body(6, 12)}
        new = {"main": ["call:F", JR_RA, NOP], "F": changed}
        matcher, old_a, new_a = self.match(old, new)
        status = matcher.status(old_a["F"])
        self.assertEqual(status["status"], "caller")
        self.assertEqual(status["new"], new_a["F"])
        self.assertLess(status["similarity"], 0.75)

    def test_a_rewritten_function_is_not_paired_by_its_caller_alone(self):
        old = {"main": ["call:F", JR_RA, NOP], "F": body(6, 12)}
        new = {"main": ["call:F", JR_RA, NOP], "F": [0x00851021] * 12 + [JR_RA, NOP]}
        matcher, old_a, _ = self.match(old, new)
        status = matcher.status(old_a["F"])
        self.assertEqual(status["status"], "unmatched")
        self.assertNotIn(old_a["F"], matcher.match)

    def test_import_stubs_with_identical_bodies_match_by_nid(self):
        stub = body(8, 6)
        old = {"main": ["call:S1", "call:S2", JR_RA, NOP], "S1": stub, "S2": stub}
        new = {"main": ["call:S2", "call:S1", JR_RA, NOP], "S2": stub, "S1": stub}
        old_cfg, old_a = self.fixture.analyse("o", old)
        new_cfg, new_a = self.fixture.analyse("n", new)
        old_module = binding_carry.Module(json.loads(old_cfg.read_text(encoding="utf-8")),
                                          {old_a["S1"]: "0xaaaa0001", old_a["S2"]: "0xbbbb0002"})
        new_module = binding_carry.Module(json.loads(new_cfg.read_text(encoding="utf-8")),
                                          {new_a["S1"]: "0xaaaa0001", new_a["S2"]: "0xbbbb0002"})
        blind = binding_carry.Matcher(binding_carry.Module(json.loads(old_cfg.read_text(encoding="utf-8"))),
                                      binding_carry.Module(json.loads(new_cfg.read_text(encoding="utf-8"))), 0.75, 0.05)
        blind.run()
        self.assertEqual(blind.status(old_a["S1"])["status"], "ambiguous", "without NIDs the stubs are twins")
        matcher = binding_carry.Matcher(old_module, new_module, 0.75, 0.05)
        matcher.run()
        self.assertEqual(matcher.status(old_a["S1"]), {"status": "exact", "new": new_a["S1"], "similarity": 1.0})
        self.assertEqual(matcher.status(old_a["S2"])["new"], new_a["S2"])

    def test_a_manifest_without_bindings_is_refused(self):
        path = Path(self._tmp.name) / "plain.json"
        path.write_text((ROOT / "assets/titles/display-smoke.json").read_text(encoding="utf-8"), encoding="utf-8")
        args = type("Args", (), dict(old_cfg="a", new_cfg="b", manifest=str(path), old_imports=None,
                                     new_imports=None, accept_fuzzy=False, min_similarity=0.75, margin=0.05))()
        with self.assertRaises(binding_carry.BindingCarryError) as raised:
            binding_carry.run(args)
        self.assertEqual(raised.exception.code, "CARRY_MANIFEST")


if __name__ == "__main__":
    unittest.main()
