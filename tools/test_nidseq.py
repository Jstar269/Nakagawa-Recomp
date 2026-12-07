# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
#
# Synthetic fail-closed tests for tools/nidseq.py (issue #354).
# No retail assets, traces, or import tables: every fixture is synthesized here.
# The suite was first run against the pre-fix tool to record the failing-before
# behavior (zero-vs-zero agreement, prefix-as-equivalence, DIVERGE with exit 0,
# KeyError crash on a missing import table); now it pins the fail-closed contract.
import contextlib
import io
import os
import re
import subprocess
import sys
import tempfile
import unittest

TOOLS = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(TOOLS, "nidseq.py")

STUBS = [0x08A00000, 0x08A00008, 0x08A00010, 0x08A00018]
NIDS = [0x00000111, 0x00000222, 0x00000333, 0x00000444]
FILLER_PC = 0x08800100


def run_tool(argv):
    proc = subprocess.run(
        [sys.executable, "-I", TOOL] + argv,
        capture_output=True,
        text=True,
        cwd=TOOLS,
        encoding="utf-8",
        errors="replace",
        timeout=60,
    )
    return proc.returncode, proc.stdout + proc.stderr


class TestNidseqFailClosed(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.d = self._tmp.name
        self.n = 0

    def write_imports(self, entries, name="imports.toml"):
        """entries: list of (stub, nid) pairs; an empty list writes `import = []`."""
        p = os.path.join(self.d, name)
        with open(p, "w", newline="\n") as f:
            if entries:
                for stub, nid in entries:
                    f.write("[[import]]\n")
                    f.write(f"stub = 0x{stub:08x}\n")
                    f.write('lib = "sceUtility"\n')
                    f.write(f"nid = 0x{nid:08x}\n")
            else:
                f.write("import = []\n")
        return p

    def trace(self, seq, name=None, extra_lines=()):
        """seq: list of stub pcs to hit; renders the stub's jr line plus a filler step."""
        self.n += 1
        p = os.path.join(self.d, name or f"t{self.n}.trace")
        lines = list(extra_lines)
        for pc in seq:
            lines.append(f"{len(lines)} pc=0x{pc:08x} op=0x03e00008 r2=0x1")
            lines.append(f"{len(lines)} pc=0x{FILLER_PC:08x} op=0x00000000 r2=0x0")
        with open(p, "w", newline="\n") as f:
            if lines:
                f.write("\n".join(lines) + "\n")
        return p

    def toml_with(self, entries):
        return self.write_imports([(STUBS[i], NIDS[i]) for i in entries])

    # --- verification mode, default (exact equality) -----------------------

    def test_exact_nonempty_sequence_verifies(self):
        toml = self.toml_with(range(3))
        rc, out = run_tool([toml, self.trace(STUBS[:3]), self.trace(STUBS[:3])])
        self.assertEqual(rc, 0, out)
        self.assertIn("VERIFIED: import sequences identical (3 imports)", out)

    def test_divergence_fails_nonzero(self):
        toml = self.toml_with(range(4))
        rc, out = run_tool([toml, self.trace(STUBS[:2]), self.trace([STUBS[0], STUBS[3]])])
        self.assertEqual(rc, 1, out)
        self.assertIn("DIVERGE at import 1", out)
        self.assertIn("FAILED: import sequences diverge", out)
        self.assertIn("recomp=sceUtility.0x00000222", out)
        self.assertIn("oracle=sceUtility.0x00000444", out)

    def test_zero_vs_zero_fails(self):
        toml = self.toml_with(range(2))
        rc, out = run_tool([toml, self.trace([]), self.trace([])])
        self.assertEqual(rc, 1, out)
        self.assertIn("zero imports compared", out)
        self.assertNotIn("VERIFIED", out)

    def test_recomp_strict_prefix_of_oracle_fails_by_default(self):
        toml = self.toml_with(range(3))
        rc, out = run_tool([toml, self.trace(STUBS[:2]), self.trace(STUBS[:3])])
        self.assertEqual(rc, 1, out)
        self.assertIn("strict prefix of the oracle sequence (2 of 3 imports", out)
        self.assertIn("--allow-prefix", out)
        self.assertNotIn("VERIFIED", out)

    def test_oracle_strict_prefix_of_recomp_fails(self):
        toml = self.toml_with(range(3))
        rc, out = run_tool([toml, self.trace(STUBS[:3]), self.trace(STUBS[:2])])
        self.assertEqual(rc, 1, out)
        self.assertIn("shorter than the recomp sequence (2 of 3 imports", out)
        self.assertNotIn("VERIFIED", out)

    def test_empty_import_table_fails_in_comparison_mode(self):
        toml = self.write_imports([])
        rc, out = run_tool([toml, self.trace([]), self.trace([])])
        self.assertEqual(rc, 2, out)
        self.assertIn("empty import table", out)

    def test_missing_import_table_fails(self):
        toml = self.write_imports([(STUBS[0], NIDS[0])])
        with open(toml, "w", newline="\n") as f:
            f.write('[other]\nkey = 1\n')
        rc, out = run_tool([toml, self.trace([STUBS[0]]), self.trace([STUBS[0]])])
        self.assertEqual(rc, 2, out)
        self.assertIn("missing or non-list top-level 'import' table", out)

    # --- explicit prefix mode ---------------------------------------------

    def test_allow_prefix_accepts_recomp_strict_prefix(self):
        toml = self.toml_with(range(3))
        rc, out = run_tool([toml, self.trace(STUBS[:2]), self.trace(STUBS[:3]), "--allow-prefix"])
        self.assertEqual(rc, 0, out)
        self.assertIn(
            "PREFIX-MATCH (--allow-prefix): recomp sequence is a strict prefix of the "
            "oracle sequence (2 of 3 imports agree)",
            out,
        )

    def test_allow_prefix_accepts_oracle_strict_prefix(self):
        toml = self.toml_with(range(3))
        rc, out = run_tool([toml, self.trace(STUBS[:3]), self.trace(STUBS[:2]), "--allow-prefix"])
        self.assertEqual(rc, 0, out)
        self.assertIn(
            "PREFIX-MATCH (--allow-prefix): oracle sequence is a strict prefix of the "
            "recomp sequence (2 of 3 imports agree)",
            out,
        )

    def test_allow_prefix_still_rejects_divergence(self):
        toml = self.toml_with(range(4))
        rc, out = run_tool([toml, self.trace(STUBS[:2]), self.trace([STUBS[0], STUBS[3]]), "--allow-prefix"])
        self.assertEqual(rc, 1, out)
        self.assertIn("FAILED: import sequences diverge", out)

    def test_allow_prefix_still_rejects_zero_compared(self):
        toml = self.toml_with(range(2))
        rc, out = run_tool([toml, self.trace([]), self.trace([]), "--allow-prefix"])
        self.assertEqual(rc, 1, out)
        self.assertIn("zero imports compared", out)

    def test_allow_prefix_reports_verified_for_exact_match(self):
        toml = self.toml_with(range(2))
        rc, out = run_tool([toml, self.trace(STUBS[:2]), self.trace(STUBS[:2]), "--allow-prefix"])
        self.assertEqual(rc, 0, out)
        self.assertIn("VERIFIED: import sequences identical (2 imports)", out)

    # --- informational mode ------------------------------------------------

    def test_single_trace_informational_mode_exits_zero_without_equivalence_claim(self):
        toml = self.toml_with(range(3))
        rc, out = run_tool([toml, self.trace(STUBS[:3])])
        self.assertEqual(rc, 0, out)
        self.assertIn("sceUtility.0x00000222", out)
        self.assertIn("informational extraction mode: no oracle trace supplied; no equivalence claim made", out)
        self.assertNotIn("VERIFIED", out)
        self.assertNotIn("AGREE", out)
        self.assertNotIn("PREFIX-MATCH", out)

    def test_informational_mode_still_fails_on_malformed_trace(self):
        toml = self.toml_with(range(2))
        rc, out = run_tool([toml, self.trace([STUBS[0]], extra_lines=[""])])
        self.assertEqual(rc, 1, out)
        self.assertIn("malformed trace record", out)

    # --- malformed data ------------------------------------------------------

    def test_malformed_trace_line_fails_in_verification(self):
        toml = self.toml_with(range(2))
        bad = self.trace(STUBS[:2], extra_lines=["7 only two fields"])
        rc, out = run_tool([toml, bad, self.trace(STUBS[:2])])
        self.assertEqual(rc, 1, out)
        self.assertIn("malformed trace record", out)
        self.assertNotIn("VERIFIED", out)

    def test_malformed_pc_field_fails(self):
        toml = self.toml_with(range(2))
        bad = self.trace(STUBS[:1], extra_lines=["7 pc=0xzz op=0x03e00008"])
        rc, out = run_tool([toml, bad, self.trace(STUBS[:1])])
        self.assertEqual(rc, 1, out)
        self.assertIn("malformed pc field", out)

    def test_import_entry_missing_fields_fails(self):
        toml = self.write_imports([(STUBS[0], NIDS[0])])
        with open(toml, "w", newline="\n") as f:
            f.write("[[import]]\nstub = 0x08a00000\nlib = \"sceUtility\"\n")
        rc, out = run_tool([toml, self.trace([STUBS[0]]), self.trace([STUBS[0]])])
        self.assertEqual(rc, 2, out)
        self.assertIn("entry 0 lacks stub/lib/nid fields", out)

    def test_import_entry_non_u32_stub_fails(self):
        toml = self.write_imports([(STUBS[0], NIDS[0])])
        with open(toml, "w", newline="\n") as f:
            f.write("[[import]]\nstub = \"0x08a00000\"\nlib = \"sceUtility\"\nnid = 0x111\n")
        rc, out = run_tool([toml, self.trace([STUBS[0]]), self.trace([STUBS[0]])])
        self.assertEqual(rc, 2, out)
        self.assertIn("non-u32 stub value", out)

    def test_import_entry_non_string_lib_fails(self):
        toml = self.write_imports([(STUBS[0], NIDS[0])])
        with open(toml, "w", newline="\n") as f:
            f.write("[[import]]\nstub = 0x08a00000\nlib = 12345\nnid = 0x111\n")
        rc, out = run_tool([toml, self.trace([STUBS[0]]), self.trace([STUBS[0]])])
        self.assertEqual(rc, 2, out)
        self.assertIn("non-string lib value", out)

    def test_different_stub_pcs_with_same_nid_sequence_verifies(self):
        # STUBS[0] and STUBS[1] both map to NIDS[0] in imports.toml
        toml = os.path.join(self.d, "imports_dup.toml")
        with open(toml, "w", newline="\n") as f:
            f.write("[[import]]\nstub = 0x08a00000\nlib = \"sceUtility\"\nnid = 0x00000111\n")
            f.write("[[import]]\nstub = 0x08a00008\nlib = \"sceUtility\"\nnid = 0x00000111\n")
        # Trace 1 hits STUBS[0], Trace 2 hits STUBS[1]. Both represent NID 0x111.
        rc, out = run_tool([toml, self.trace([STUBS[0]]), self.trace([STUBS[1]])])
        self.assertEqual(rc, 0, out)
        self.assertIn("VERIFIED: import sequences identical (1 imports)", out)

    def test_a_return_in_a_small_gap_between_stub_runs_is_not_an_import(self):
        # imports.py emits every slot of every stub region (unclaimed slots under the
        # unattributed marker), so a gap in the map is not stub text: STUBS[0] and
        # STUBS[3] are two one-slot runs, and a jr $ra at STUBS[1] or STUBS[2] (8 and
        # 16 bytes past the first run) is an ordinary function return.
        toml = self.toml_with([0, 3])
        for gap_pc in (STUBS[1], STUBS[2]):
            with self.subTest(pc=hex(gap_pc)):
                rc, out = run_tool([toml, self.trace([gap_pc]), self.trace([gap_pc])])
                self.assertEqual(rc, 1, out)
                self.assertIn("FAIL: zero imports compared", out)
                self.assertNotIn("VERIFIED", out)
        rc, out = run_tool([toml, self.trace([STUBS[0], STUBS[1], STUBS[3]]), self.trace([STUBS[0], STUBS[3]])])
        self.assertEqual(rc, 0, out)
        self.assertIn("VERIFIED: import sequences identical (2 imports)", out)

    def test_duplicate_stub_address_fails(self):
        toml = self.write_imports([(STUBS[0], NIDS[0])])
        with open(toml, "w", newline="\n") as f:
            for _ in range(2):
                f.write("[[import]]\nstub = 0x08a00000\nlib = \"sceUtility\"\nnid = 0x111\n")
        rc, out = run_tool([toml, self.trace([STUBS[0]]), self.trace([STUBS[0]])])
        self.assertEqual(rc, 2, out)
        self.assertIn("duplicate stub address", out)

    def test_malformed_toml_fails(self):
        toml = self.write_imports([(STUBS[0], NIDS[0])])
        with open(toml, "w", newline="\n") as f:
            f.write("[[import]]\nstup = 1\n")
        rc, out = run_tool([toml, self.trace([STUBS[0]]), self.trace([STUBS[0]])])
        self.assertEqual(rc, 2, out)
        self.assertIn("entry 0 lacks stub/lib/nid fields", out)

    # --- CLI errors ----------------------------------------------------------

    def test_unknown_option_is_a_usage_error(self):
        toml = self.toml_with(range(2))
        rc, out = run_tool([toml, self.trace(STUBS[:1]), "--bogus"])
        self.assertEqual(rc, 2, out)
        self.assertIn("usage: nidseq.py", out)

    def test_wrong_arity_is_a_usage_error(self):
        toml = self.toml_with(range(2))
        t = self.trace(STUBS[:1])
        for argv in ([], [toml], [toml, t, t, t]):
            rc, out = run_tool(argv)
            self.assertEqual(rc, 2, out)
            self.assertIn("usage: nidseq.py", out)

    def test_missing_files_are_usage_errors(self):
        toml = self.toml_with(range(2))
        t = self.trace(STUBS[:1])
        ghost = os.path.join(self.d, "ghost.trace")
        rc, out = run_tool([os.path.join(self.d, "no.toml"), t, t])
        self.assertEqual(rc, 2, out)
        self.assertIn("cannot read import map", out)
        rc, out = run_tool([toml, ghost, t])
        self.assertEqual(rc, 2, out)
        self.assertIn("cannot read trace", out)
        rc, out = run_tool([toml, t, ghost])
        self.assertEqual(rc, 2, out)
        self.assertIn("cannot read oracle trace", out)


class TestNidseqUnit(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, TOOLS)
        global nidseq
        import nidseq as m

        cls.m = m

    def test_stub_runs_are_strictly_contiguous_slots(self):
        imp = {STUBS[0]: ("l", 1), STUBS[1]: ("l", 2), STUBS[3]: ("l", 4)}
        self.assertEqual(
            self.m._stub_runs(imp), ((STUBS[0], STUBS[1] + 8), (STUBS[3], STUBS[3] + 8))
        )

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.d = self._tmp.name

    def write(self, text):
        p = os.path.join(self.d, "imports.toml")
        with open(p, "w", newline="\n") as f:
            f.write(text)
        return p

    def test_import_range_derived_from_stub_min_max(self):
        p = self.write(
            "".join(
                f"[[import]]\nstub = 0x{s:08x}\nlib = \"sceUtility\"\nnid = 0x{n:08x}\n"
                for s, n in zip(STUBS, NIDS, strict=True)
            )
        )
        imp, s0, s1 = self.m.load_imports(p)
        self.assertEqual((s0, s1), (0x08A00000, 0x08A00020))
        self.assertEqual(len(imp), 4)
        self.assertEqual(imp[STUBS[2]], ("sceUtility", NIDS[2]))

    def test_nid_seq_orders_stub_hits_and_skips_fillers(self):
        p = self.write(
            "".join(
                f"[[import]]\nstub = 0x{s:08x}\nlib = \"sceUtility\"\nnid = 0x{n:08x}\n"
                for s, n in zip(STUBS, NIDS, strict=True)
            )
        )
        imp, s0, s1 = self.m.load_imports(p)
        tp = os.path.join(self.d, "t.trace")
        lines = []
        for pc in [STUBS[1], STUBS[0], STUBS[1]]:
            lines.append(f"{len(lines)} pc=0x{pc:08x} op=0x03e00008 r2=0x1")
            lines.append(f"{len(lines)} pc=0x{FILLER_PC:08x} op=0x00000000 r2=0x0")
        with open(tp, "w", newline="\n") as f:
            f.write("\n".join(lines) + "\n")
        seq = self.m.nid_seq(tp, imp, s0, s1)
        self.assertEqual([pc for pc, _ in seq], [STUBS[1], STUBS[0], STUBS[1]])
        self.assertEqual([v for _, v in seq], [imp[STUBS[1]], imp[STUBS[0]], imp[STUBS[1]]])

    def test_verify_sequences_exact_prefix_and_divergence(self):
        imp = {STUBS[0]: ("l", 1), STUBS[1]: ("l", 2)}
        mine = [(STUBS[0], imp[STUBS[0]]), (STUBS[1], imp[STUBS[1]])]
        orac = [(STUBS[0], imp[STUBS[0]]), (STUBS[1], imp[STUBS[1]])]
        self.assertEqual(self.m.verify_sequences(mine, orac, allow_prefix=False), 0)
        self.assertEqual(self.m.verify_sequences(mine[:1], orac, allow_prefix=False), 1)
        self.assertEqual(self.m.verify_sequences(mine, orac[:1], allow_prefix=False), 1)
        self.assertEqual(self.m.verify_sequences(mine[:1], orac, allow_prefix=True), 0)
        self.assertEqual(self.m.verify_sequences([], [], allow_prefix=False), 1)

    def test_detached_stub_runs_do_not_capture_intervening_function_returns(self):
        # Two detached stub runs: 0x08801000..0x08801010 and 0x08a00000..0x08a00010.
        # An ordinary function return (op=0x03e00008) at 0x08900000 in between must be ignored.
        p = self.write(
            "[[import]]\nstub = 0x08801000\nlib = \"sceUtility\"\nnid = 0x111\n"
            "[[import]]\nstub = 0x08801008\nlib = \"sceUtility\"\nnid = 0x222\n"
            "[[import]]\nstub = 0x08a00000\nlib = \"sceUtility\"\nnid = 0x333\n"
            "[[import]]\nstub = 0x08a00008\nlib = \"sceUtility\"\nnid = 0x444\n"
        )
        imp, s0, s1 = self.m.load_imports(p)
        tp = os.path.join(self.d, "detached.trace")
        with open(tp, "w", newline="\n") as f:
            f.write("0 pc=0x08801000 op=0x03e00008 r2=0x0\n")
            f.write("1 pc=0x08900000 op=0x03e00008 r2=0x0\n")
            f.write("2 pc=0x08a00000 op=0x03e00008 r2=0x0\n")
        seq = self.m.nid_seq(tp, imp, s0, s1)
        self.assertEqual([pc for pc, _ in seq], [0x08801000, 0x08A00000])

    def test_informational_limit_is_reported_when_truncated(self):
        toml = self.write(
            "".join(
                f"[[import]]\nstub = 0x{s:08x}\nlib = \"sceUtility\"\nnid = 0x{n:08x}\n"
                for s, n in zip(STUBS[:3], NIDS[:3], strict=True)
            )
        )
        tp = os.path.join(self.d, "three.trace")
        with open(tp, "w", newline="\n") as f:
            for i, s in enumerate(STUBS[:3]):
                f.write(f"{i} pc=0x{s:08x} op=0x03e00008 r2=0x0\n")
        old_limit = self.m.DEFAULT_IMPORT_SCAN_LIMIT
        self.m.DEFAULT_IMPORT_SCAN_LIMIT = 2
        try:
            import contextlib
            import io
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = self.m.main(["nidseq.py", toml, tp])
            self.assertEqual(rc, 0)
            self.assertIn("TRUNCATED", out.getvalue())
        finally:
            self.m.DEFAULT_IMPORT_SCAN_LIMIT = old_limit

    def test_non_ascii_trace_bytes_fail_with_named_error_not_traceback(self):
        toml = self.write(
            f"[[import]]\nstub = 0x{STUBS[0]:08x}\nlib = \"sceUtility\"\nnid = 0x{NIDS[0]:08x}\n"
        )
        tp = os.path.join(self.d, "corrupt.trace")
        with open(tp, "wb") as f:
            f.write(b"0 pc=0x08a00000 op=0x03e00008 \x81\xff\n")
        rc, out = run_tool([toml, tp])
        self.assertEqual(rc, 1, out)
        self.assertIn("ERROR:", out)
        self.assertNotIn("Traceback", out)

    # --- behaviours a mutation survey found unguarded ------------------------

    def entry(self, stub, nid, lib='"sceUtility"', extra=""):
        return f"[[import]]\nstub = {stub}\nlib = {lib}\nnid = {nid}\n{extra}"

    def write_trace(self, lines, name="u.trace"):
        p = os.path.join(self.d, name)
        with open(p, "wb") as f:
            f.write(b"".join(ln if isinstance(ln, bytes) else ln.encode("ascii") + b"\n" for ln in lines))
        return p

    def jr(self, pc, n=0):
        return f"{n} pc=0x{pc:08x} op=0x03e00008 r2=0x0"

    def run_main(self, argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = self.m.main(["nidseq.py"] + argv)
        return rc, out.getvalue(), err.getvalue()

    def test_import_map_accepts_the_full_u32_range_and_rejects_beyond_it(self):
        """A stub or NID of 0 or 0xFFFFFFFF is a valid u32 and must load; one past the
        range, a negative, or a boolean is a corrupt map and must be a named error, so a
        damaged import table can never be read as a different, valid one."""
        top = 2**32 - 1
        imp, s0, _s1 = self.m.load_imports(self.write(self.entry(0, top) + self.entry(top, 0)))
        self.assertEqual(imp[0], ("sceUtility", top))
        self.assertEqual(imp[top], ("sceUtility", 0))
        self.assertEqual(s0, 0)
        bad = [
            (self.entry(2**32, 1), "non-u32 stub"),
            (self.entry(-1, 1), "non-u32 stub"),
            (self.entry("true", 1), "non-u32 stub"),
            (self.entry(8, 2**32), "non-u32 nid"),
            (self.entry(8, -1), "non-u32 nid"),
            (self.entry(8, "true"), "non-u32 nid"),
            (self.entry(8, '"0x1"'), "non-u32 nid"),
        ]
        for text, msg in bad:
            with self.subTest(text=text):
                with self.assertRaisesRegex(self.m.NidseqError, msg):
                    self.m.load_imports(self.write(text))

    def test_import_map_tolerates_extra_fields_and_refuses_non_table_shapes(self):
        """Extra keys on an import entry (a name, a comment) are not corruption, but a
        non-table entry or a non-list `import` value is, and must be a named error rather
        than a crash."""
        imp, _s0, _s1 = self.m.load_imports(self.write(self.entry(8, 1, extra='name = "sceFoo"\n')))
        self.assertEqual(imp[8], ("sceUtility", 1))
        with self.assertRaisesRegex(self.m.NidseqError, "entry 0 lacks"):
            self.m.load_imports(self.write("import = [1]\n"))
        with self.assertRaisesRegex(self.m.NidseqError, "non-list"):
            self.m.load_imports(self.write("import = 5\n"))

    def test_stub_runs_edge_cases(self):
        """An empty map has no stub regions, and slots that are not exactly 8 bytes apart
        are separate regions: merging them would make a jr $ra between them look like an
        import."""
        self.assertEqual(self.m._stub_runs({}), ())
        imp = {0x1000: ("l", 1), 0x1004: ("l", 2)}
        self.assertEqual(self.m._stub_runs(imp), ((0x1000, 0x1008), (0x1004, 0x100C)))

    def test_nid_seq_without_a_map_uses_the_range_and_keeps_unresolved_stubs_distinct(self):
        """With no import map, every jr $ra inside [s0, s1) is an unresolved import keyed by
        its own pc, so two different unresolved stubs never compare as the same import."""
        tp = self.write_trace([self.jr(0x1000), self.jr(0x1008), self.jr(0x2000)])
        seq = self.m.nid_seq(tp, {}, 0x1000, 0x1010)
        self.assertEqual(seq, [(0x1000, ("?", 0x1000)), (0x1008, ("?", 0x1008))])

    def test_nid_seq_limit_stops_at_exactly_limit_imports(self):
        """The runaway bound returns exactly `limit` imports, not one more or all of them."""
        imp = {s: ("l", i) for i, s in enumerate(STUBS)}
        tp = self.write_trace([self.jr(s, i) for i, s in enumerate(STUBS)])
        self.assertEqual(len(self.m.nid_seq(tp, imp, STUBS[0], STUBS[-1] + 8, limit=2)), 2)
        self.assertEqual(len(self.m.nid_seq(tp, imp, STUBS[0], STUBS[-1] + 8, limit=4)), 4)
        self.assertEqual(len(self.m.nid_seq(tp, imp, STUBS[0], STUBS[-1] + 8)), 4)

    def test_nid_seq_skips_comment_lines(self):
        """A `#` comment line, at the top or between records, is not a record and must not
        be reported as a malformed trace."""
        tp = self.write_trace(["# header", self.jr(STUBS[0]), "# note", self.jr(STUBS[1], 1)])
        imp = {STUBS[0]: ("l", 1), STUBS[1]: ("l", 2)}
        seq = self.m.nid_seq(tp, imp, STUBS[0], STUBS[1] + 8)
        self.assertEqual([pc for pc, _ in seq], STUBS[:2])

    def test_nid_seq_rejects_each_malformed_record_shape(self):
        """A truncated record, a wrong field tag or a signed pc is corruption: it must be a
        named error, never a crash and never silently skipped or accepted, so a damaged
        trace cannot shrink or alter the observed import sequence."""
        imp = {STUBS[0]: ("l", 1)}
        pc = f"0x{STUBS[0]:08x}"
        cases = [
            f"1 pc={pc}",
            f"1 xx={pc} op=0x03e00008",
            f"1 pc={pc} xx=0x03e00008",
            "1 pc=0x-8a00000 op=0x00000000",
        ]
        for line in cases:
            with self.subTest(line=line):
                tp = self.write_trace([line])
                with self.assertRaisesRegex(self.m.NidseqError, "malformed"):
                    self.m.nid_seq(tp, imp, STUBS[0], STUBS[0] + 8)

    def test_undecodable_trace_error_names_line_one_and_refuses_non_ascii(self):
        """An undecodable first line is reported at line 1 (not line 0), and any non-ASCII
        byte, even valid UTF-8, is refused rather than silently accepted."""
        imp = {STUBS[0]: ("l", 1)}
        for name, tail in (("bad.trace", b"\x81\xff"), ("utf8.trace", "é".encode())):
            with self.subTest(name=name):
                tp = self.write_trace([b"0 pc=0x08a00000 op=0x03e00008 " + tail + b"\n"], name=name)
                with self.assertRaises(self.m.NidseqError) as cm:
                    self.m.nid_seq(tp, imp, STUBS[0], STUBS[0] + 8)
                self.assertIn(f"{tp}:1:", str(cm.exception))

    def test_empty_side_never_verifies_even_with_allow_prefix(self):
        """An empty sequence is no evidence: against a non-empty one it must fail even under
        --allow-prefix, which would otherwise read it as a strict prefix."""
        one = [(STUBS[0], ("l", 1))]
        for mine, orac in (([], one), (one, [])):
            with self.subTest(mine=len(mine), orac=len(orac)):
                for allow in (False, True):
                    with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                        self.assertEqual(self.m.verify_sequences(mine, orac, allow_prefix=allow), 1)

    def test_failure_diagnostics_go_to_stderr(self):
        """Callers capture stderr to learn why a verification failed: the zero-compared and
        strict-prefix failures must be written there, not to stdout."""
        one = [(STUBS[0], ("l", 1))]
        two = one + [(STUBS[1], ("l", 2))]
        for mine, orac, text in (([], [], "zero imports compared"), (one, two, "strict prefix of the oracle")):
            with self.subTest(text=text):
                out, err = io.StringIO(), io.StringIO()
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                    self.assertEqual(self.m.verify_sequences(mine, orac), 1)
                self.assertIn(text, err.getvalue())
                self.assertNotIn(text, out.getvalue())

    def test_main_reports_stub_range_and_import_count(self):
        """The first output line states the stub range derived from the map and the number
        of mapped imports, so a user can see which region was scanned."""
        toml = self.write("".join(self.entry(s, n) for s, n in zip(STUBS, NIDS, strict=True)))
        tp = self.write_trace([self.jr(STUBS[0])])
        rc, out, _err = self.run_main([toml, tp])
        self.assertEqual(rc, 0)
        self.assertIn("stub range: 0x08a00000..0x08a00020 (4 imports)", out)

    def test_main_informational_limit_boundary_and_truncated_listing(self):
        """A trace with exactly `limit` imports is complete and must not be flagged
        TRUNCATED; one with more is cut to exactly `limit` and the reported count matches."""
        toml = self.write("".join(self.entry(s, n) for s, n in zip(STUBS[:3], NIDS, strict=False)))
        exact = self.write_trace([self.jr(s, i) for i, s in enumerate(STUBS[:2])], name="exact.trace")
        over = self.write_trace([self.jr(s, i) for i, s in enumerate(STUBS[:3])], name="over.trace")
        old = self.m.DEFAULT_IMPORT_SCAN_LIMIT
        self.m.DEFAULT_IMPORT_SCAN_LIMIT = 2
        try:
            rc, out, _err = self.run_main([toml, exact])
            self.assertEqual(rc, 0)
            self.assertNotIn("TRUNCATED", out)
            self.assertIn(f"{exact}: 2 imports", out)
            rc, out, _err = self.run_main([toml, over])
            self.assertEqual(rc, 0)
            self.assertIn("TRUNCATED: stopped at 2 imports", out)
            self.assertIn(f"{over}: 2 imports\n", out)
            self.assertEqual(len(re.findall(r"^\s+\d+ sceUtility\.0x", out, re.M)), 2)
        finally:
            self.m.DEFAULT_IMPORT_SCAN_LIMIT = old

    def test_main_lists_at_most_forty_imports(self):
        """The printed import listing is capped at 40 entries while the count line reports
        them all, so a long trace gives a bounded, but honest, summary."""
        stubs = [0x08A00000 + 8 * i for i in range(45)]
        toml = self.write("".join(self.entry(s, i + 1) for i, s in enumerate(stubs)))
        tp = self.write_trace([self.jr(s, i) for i, s in enumerate(stubs)])
        rc, out, _err = self.run_main([toml, tp])
        self.assertEqual(rc, 0)
        self.assertIn(f"{tp}: 45 imports\n", out)
        self.assertEqual(len(re.findall(r"^\s+\d+ sceUtility\.0x", out, re.M)), 40)

    def test_malformed_oracle_trace_fails_with_a_named_error(self):
        """A corrupt oracle trace is an error (exit 1), never a pass: the oracle is half of
        the comparison, so damage there must not be read as agreement."""
        toml = self.write(self.entry(STUBS[0], NIDS[0]))
        good = self.write_trace([self.jr(STUBS[0])], name="good.trace")
        bad = self.write_trace([self.jr(STUBS[0]), "7 only two fields"], name="bad.trace")
        rc, out, err = self.run_main([toml, good, bad])
        self.assertEqual(rc, 1)
        self.assertIn("malformed trace record", err)
        self.assertNotIn("VERIFIED", out)


if __name__ == "__main__":
    unittest.main()
