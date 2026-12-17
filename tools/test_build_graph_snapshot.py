# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for the read-only build graph snapshot (tools/build_graph_snapshot.py).

Guards the dependency-file parsing (including gcc -MP phony header rules and
continuation lines), unit deduplication, and the prereq categorization that
the compiler-neutral build manifest baseline relies on.
"""

from __future__ import annotations

import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import build_graph_snapshot as bgs

# A realistic gcc -MMD file: backslash-continued prereq lines plus -MP phony
# header rules. Each continuation is one literal backslash at end of line.
SAMPLE_D = (
    "build/hst/hle.o: src/rt/hle.c \\\n"
    " src/rt/atrac3p_bridge.h \\\n"
    " src/rt/fp_convert.h\n"
    "build/hst/hle.o: src/rt/atrac3p_bridge.h\n"
    "src/rt/hle.c:\n"
    "src/rt/atrac3p_bridge.h:\n"
    "src/rt/fp_convert.h:\n"
)


class DepFileParsingTests(unittest.TestCase):
    def test_phony_header_rules_are_skipped(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td) / "hle.d"
            d.write_text(SAMPLE_D, encoding="utf-8")
            parsed = bgs._parse_d(d)
        self.assertEqual(set(parsed), {"build/hst/hle.o"})
        self.assertEqual(
            sorted(parsed["build/hst/hle.o"]),
            sorted(["src/rt/hle.c", "src/rt/atrac3p_bridge.h", "src/rt/fp_convert.h"]),
        )

    def test_duplicate_object_rules_are_merged(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td) / "x.d"
            d.write_text("o.o: a.h\n" "o.o: b.h c.h\n" "a.h:\n" "b.h:\n" "c.h:\n", encoding="utf-8")
            parsed = bgs._parse_d(d)
        self.assertEqual(sorted(parsed["o.o"]), ["a.h", "b.h", "c.h"])

    def test_drive_letter_targets_keep_their_whole_path(self) -> None:
        # An absolute BUILD_ROOT on Windows puts a drive letter in the -MT target.
        with tempfile.TemporaryDirectory() as td:
            d = Path(td) / "a.d"
            d.write_text("C:/w/build/hst/a.o: src/rt/a.c C:/w/build/hst/gen.h \\\n src/rt/b.h\n"
                         "src/rt/b.h:\n", encoding="utf-8")
            parsed = bgs._parse_d(d)
        self.assertEqual(parsed, {"C:/w/build/hst/a.o": ["src/rt/a.c", "C:/w/build/hst/gen.h", "src/rt/b.h"]})

    def test_categorize_sorts_paths_into_unit_families(self) -> None:
        bd = "build/hst"
        self.assertEqual(bgs._categorize("src/rt/hle.c", bd, "hst"), "runtime_source")
        self.assertEqual(bgs._categorize("src/rt/recomp.h", bd, "hst"), "runtime_header")
        self.assertEqual(bgs._categorize("build/hst/hst_recomp_0.c", bd, "hst"), "generated_source_or_header")
        # generated headers (hst_recomp_funcs.h) belong to the generated unit family
        self.assertEqual(bgs._categorize("build/hst/hst_recomp_funcs.h", bd, "hst"), "generated_source_or_header")
        self.assertEqual(bgs._categorize(".recomp-profile-x", bd, "hst"), "profile_stamp")


class SnapshotTests(unittest.TestCase):
    def test_snapshot_dedupes_and_counts_units(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bd = Path(td)
            (bd / "hle.d").write_text(SAMPLE_D, encoding="utf-8")
            (bd / "hst_recomp_0.d").write_text(
                "build/hst/hst_recomp_0.o: build/hst/hst_recomp_0.c src/rt/recomp.h\n",
                encoding="utf-8",
            )
            (bd / "runtime_profile.json").write_text(
                json.dumps({"sections": {"runtime": {"profile_hash": "abc123"}}}), encoding="utf-8"
            )
            (bd / "hst_recomp.c").write_text("x", encoding="utf-8")
            (bd / "hst_recomp_0.c").write_text("x", encoding="utf-8")
            (bd / "hle.o").write_bytes(b"\x00" * 8)
            snap = bgs.snapshot(bd, "hst")
        self.assertEqual(len(snap["units"]), 2)
        self.assertEqual(snap["generated_units"]["chunk_count"], 1)
        self.assertEqual(snap["profile_hashes"]["runtime"], "abc123")
        self.assertEqual(snap["outputs"]["object_count"], 1)

    def test_missing_build_dir_fails(self) -> None:
        with self.assertRaises(SystemExit):
            bgs.snapshot(Path("definitely/not/here"), "hst")


class DepFileEdgeTests(unittest.TestCase):
    def _parse(self, text: str) -> dict[str, list[str]]:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td) / "x.d"
            d.write_text(text, encoding="utf-8")
            parsed: dict[str, list[str]] = bgs._parse_d(d)
        return parsed

    def test_unreadable_dep_file_yields_no_units(self) -> None:
        """A .d file that vanished or cannot be read must not abort the whole snapshot."""
        with tempfile.TemporaryDirectory() as td:
            self.assertEqual(bgs._parse_d(Path(td) / "missing.d"), {})

    def test_continuation_without_space_keeps_prereqs_apart(self) -> None:
        """gcc may end a line with a backslash directly after a name; two headers must not fuse."""
        self.assertEqual(self._parse("o.o: a.h" + chr(92) + "\nb.h\n"), {"o.o": ["a.h", "b.h"]})

    def test_trailing_continuation_at_end_of_file_is_kept(self) -> None:
        """A dep file cut off after a backslash still reports the prerequisites it did record."""
        self.assertEqual(self._parse("o.o: a.h \\"), {"o.o": ["a.h"]})

    def test_blank_and_colonless_lines_are_ignored(self) -> None:
        """Noise in a dep file must not create units or break the rules around it."""
        self.assertEqual(self._parse("\n   \nnot a rule\no.o: a.h\n\n"), {"o.o": ["a.h"]})

    def test_object_rule_with_no_prereqs_is_a_unit(self) -> None:
        """An object rule with nothing after the colon is still a build unit."""
        self.assertEqual(self._parse("o.o:\n"), {"o.o": []})

    def test_merged_rules_keep_first_seen_order_without_repeats(self) -> None:
        """Merging repeated rules keeps order stable so snapshots diff cleanly."""
        parsed = self._parse("o.o: b.h a.h\no.o: a.h c.h\n")
        self.assertEqual(parsed["o.o"], ["b.h", "a.h", "c.h"])

    def test_target_whitespace_is_stripped_and_non_object_targets_dropped(self) -> None:
        self.assertEqual(self._parse("  o.o  : a.h\nlib.a: o.o\n"), {"o.o": ["a.h"]})


class CategorizeTests(unittest.TestCase):
    def test_every_family_is_reachable(self) -> None:
        bd = "build/hst"
        cases = {
            "build/hst/foo.h": "build_artifact",
            "build/hst/atrac3p_x.h": "build_generated_or_objdir",
            "build/hst/portable-core/x.h": "build_generated_or_objdir",
            "build/hst/hst_x.c": "generated_source_or_header",
            "build/hst/hst_recomp_x.h": "generated_source_or_header",
            "build/hst/other_recomp.h": "generated_source_or_header",
            "build/hst/zlib.h": "build_artifact",
            "src/rt/a.inc": "runtime_header",
            "include/a.h": "other_header",
            "include/a.inc": "other_header",
            "src/rt/a.c": "runtime_source",
            "src/rt/a.txt": "other",
            "tests/fixtures/a.bin": "data_or_fixture",
            "assets/a.bin": "data_or_fixture",
            "x_profile-": "profile_stamp",
            "x-profile-y": "profile_stamp",
            "tools/a.py": "other",
            "lib/a.c": "other",
        }
        for prereq, family in cases.items():
            with self.subTest(prereq=prereq):
                self.assertEqual(bgs._categorize(prereq, bd, "hst"), family)
                self.assertEqual(bgs._categorize(prereq.replace("/", "\\"), bd, "hst"), family)

    def test_build_dir_prefix_wins_over_extension_rules(self) -> None:
        """A header under the build dir is a build product even when it ends in .h."""
        self.assertEqual(bgs._categorize("build/hst/a.h", "build/hst", "hst"), "build_artifact")

    def test_game_name_is_required_for_generated_family(self) -> None:
        self.assertEqual(bgs._categorize("build/hst/foo_recomp.h", "build/hst", "xyz"), "build_artifact")
        self.assertEqual(bgs._categorize("build/hst/foo.c", "build/hst", "xyz"), "build_artifact")


class SnapshotContentTests(unittest.TestCase):
    def test_unit_record_fields(self) -> None:
        """Units list normalised, sorted, de-duplicated prereqs per family and whether the object exists."""
        with tempfile.TemporaryDirectory() as td:
            bd = Path(td) / "b"
            sub = bd / "sub"
            sub.mkdir(parents=True)
            present = Path(td) / "present.o"
            present.write_bytes(b"1")
            absent = Path(td) / "absent.o"
            p, a = str(present).replace("\\", "/"), str(absent).replace("\\", "/")
            (sub / "a.d").write_text(
                f"{p.replace('/', chr(92))}: src/rt/z.c src/rt/b.h src/rt/b.h tools/x.py \\\n"
                " tests/fixtures/f.bin .recomp-profile-q include/q.h\n"
                f"{a}: src/rt/a.c\n",
                encoding="utf-8",
            )
            snap = bgs.snapshot(bd, "hst")
        by_obj = {u["object"]: u for u in snap["units"]}
        self.assertEqual(set(by_obj), {p, a})
        u = by_obj[p]
        self.assertTrue(u["object_exists"])
        self.assertFalse(by_obj[a]["object_exists"])
        self.assertEqual(u["prereq_count"], 7)
        self.assertEqual(
            u["prereqs"],
            {
                "runtime_source": ["src/rt/z.c"],
                "runtime_header": ["src/rt/b.h"],
                "generated_source_or_header": [],
                "build_artifact": [],
                "profile_stamp": [".recomp-profile-q"],
                "data_or_fixture": ["tests/fixtures/f.bin"],
                "other": ["tools/x.py"],
                "other_header": ["include/q.h"],
            },
        )

    def test_same_object_in_two_dep_files_counts_once_even_with_backslashes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bd = Path(td)
            (bd / "a.d").write_text("build\\x\\o.o: a.h\n", encoding="utf-8")
            (bd / "b.d").write_text("build/x/o.o: b.h\n", encoding="utf-8")
            snap = bgs.snapshot(bd, "hst")
        self.assertEqual([u["object"] for u in snap["units"]], ["build/x/o.o"])

    def test_relative_build_dir_is_matched_against_repo_root(self) -> None:
        """Prereqs under the build dir are recognised when it sits inside the repo root."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bd = root / "build" / "hst"
            bd.mkdir(parents=True)
            (root / "build" / "hst" / "a.o").write_bytes(b"1")
            (bd / "a.d").write_text(
                "build/hst/a.o: build/hst/hst_recomp_0.c build/hst/other.h\n", encoding="utf-8"
            )
            old = bgs.ROOT
            bgs.ROOT = root
            try:
                snap = bgs.snapshot(bd, "hst")
            finally:
                bgs.ROOT = old
        unit = snap["units"][0]
        self.assertTrue(unit["object_exists"])
        self.assertEqual(unit["prereqs"]["generated_source_or_header"], ["build/hst/hst_recomp_0.c"])
        self.assertEqual(unit["prereqs"]["build_artifact"], ["build/hst/other.h"])

    def test_build_dir_outside_repo_uses_forward_slash_path(self) -> None:
        """An absolute build dir outside the repo still classifies its own files as build products."""
        with tempfile.TemporaryDirectory() as td:
            bd = Path(td)
            norm = str(bd).replace("\\", "/")
            (bd / "a.d").write_text(f"{norm}/a.o: {norm}/gen.h\n", encoding="utf-8")
            snap = bgs.snapshot(bd, "hst")
        self.assertEqual(snap["units"][0]["prereqs"]["build_artifact"], [f"{norm}/gen.h"])
        self.assertEqual(snap["build_dir"], norm)

    def test_profile_hashes(self) -> None:
        """Profile hashes come from each valid *_profile.json; broken or hashless ones never abort."""
        with tempfile.TemporaryDirectory() as td:
            bd = Path(td)
            (bd / "a_profile.json").write_text(
                json.dumps({"sections": {"first": {"profile_hash": "h1"}, "second": {"profile_hash": "h2"}}}),
                encoding="utf-8",
            )
            (bd / "b_profile.json").write_text("{not json", encoding="utf-8")
            (bd / "c_profile.json").write_text(json.dumps({"sections": {"s": {}}}), encoding="utf-8")
            (bd / "d_profile.json").write_text(json.dumps({}), encoding="utf-8")
            (bd / "e_profile.json").write_text(json.dumps({"sections": {}}), encoding="utf-8")
            (bd / "_profile.json").write_text(json.dumps({"sections": {"s": {"profile_hash": "z"}}}), encoding="utf-8")
            (bd / "f_profile.txt").write_text("x", encoding="utf-8")
            snap = bgs.snapshot(bd, "hst")
        self.assertEqual(snap["profile_hashes"], {"a": "h1", "c": "", "d": "", "e": ""})

    def test_generated_units_and_outputs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bd = Path(td)
            (bd / "hst_recomp.c").write_bytes(b"12")
            (bd / "hst_recomp_1.c").write_bytes(b"345")
            (bd / "hst_recomp_0.c").write_bytes(b"6789")
            (bd / "hst_recomp_0.o").write_bytes(b"1" * 5)
            (bd / "hst_recomp.o").write_bytes(b"1" * 6)
            (bd / "other_recomp_9.c").write_bytes(b"x" * 100)
            (bd / "other_recomp_9.o").write_bytes(b"x")
            (bd / "hst.exe").write_bytes(b"e" * 7)
            nested = bd / "obj" / "deep"
            nested.mkdir(parents=True)
            (nested / "n.o").write_bytes(b"1" * 10)
            snap = bgs.snapshot(bd, "hst")
        gen = snap["generated_units"]
        self.assertEqual(gen["source_files"], ["hst_recomp.c", "hst_recomp_0.c", "hst_recomp_1.c"])
        self.assertEqual(gen["object_files"], ["hst_recomp.o", "hst_recomp_0.o"])
        self.assertEqual(gen["generated_c_bytes"], 9)
        self.assertEqual(gen["chunk_count"], 2)
        out = snap["outputs"]
        self.assertEqual(out["exe"], "hst.exe")
        self.assertEqual(out["exe_bytes"], 7)
        self.assertEqual(out["object_bytes"], 5 + 6 + 1 + 10)
        self.assertEqual(out["object_count"], 4)
        self.assertEqual(snap["schema"], 1)
        self.assertEqual(snap["game"], "hst")
        self.assertIn("read-only", snap["method"])

    def test_directory_named_like_an_object_is_not_counted(self) -> None:
        """The object count and byte total cover the same files."""
        with tempfile.TemporaryDirectory() as td:
            bd = Path(td)
            (bd / "real.o").write_bytes(b"1" * 3)
            (bd / "dir.o").mkdir()
            (bd / "dir.o" / "inner.txt").write_bytes(b"1" * 50)
            snap = bgs.snapshot(bd, "hst")
        self.assertEqual(snap["outputs"]["object_bytes"], 3)
        self.assertEqual(snap["outputs"]["object_count"], 1)

    def test_mixed_separators_keep_prerequisites_in_their_families(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bd = root / "build" / "hst"
            bd.mkdir(parents=True)
            (bd / "a.d").write_text(
                r"a.o: src\rt\a.c src\rt\b.h src/rt/b.h tests\fixtures\f.bin assets\a.bin "
                r"build\hst\hst_recomp.c build\hst/other.h build\hst\portable-core\x.h",
                encoding="utf-8",
            )
            old = bgs.ROOT
            bgs.ROOT = root
            try:
                unit = bgs.snapshot(bd, "hst")["units"][0]
            finally:
                bgs.ROOT = old
        self.assertEqual(unit["prereq_count"], 8)
        self.assertEqual(
            unit["prereqs"],
            {
                "runtime_source": ["src/rt/a.c"],
                "runtime_header": ["src/rt/b.h"],
                "data_or_fixture": ["assets/a.bin", "tests/fixtures/f.bin"],
                "generated_source_or_header": ["build/hst/hst_recomp.c"],
                "build_artifact": ["build/hst/other.h"],
                "build_generated_or_objdir": ["build/hst/portable-core/x.h"],
                "other_header": [],
                "profile_stamp": [],
                "other": [],
            },
        )

    def test_prereq_paths_are_normalised_and_sorted(self) -> None:
        """Windows-style separators in a prereq are reported with forward slashes, in sorted order."""
        names = ["tools/f.py", "tools/b.py", "tools/e.py", "tools/a.py", "tools/d.py", "tools/c.py"]
        with tempfile.TemporaryDirectory() as td:
            bd = Path(td)
            prereqs = " ".join(n.replace("/", chr(92)) if n.endswith("b.py") else n for n in names)
            (bd / "a.d").write_text(f"o.o: {prereqs}\n", encoding="utf-8")
            snap = bgs.snapshot(bd, "hst")
        self.assertEqual(snap["units"][0]["prereqs"]["other"], sorted(names))

    def test_empty_build_dir_reports_zeroes_and_no_exe(self) -> None:
        """No generated C means zero chunks (never -1) and an absent exe is null, not a size."""
        with tempfile.TemporaryDirectory() as td:
            snap = bgs.snapshot(Path(td), "hst")
        self.assertEqual(snap["generated_units"]["chunk_count"], 0)
        self.assertEqual(snap["generated_units"]["source_files"], [])
        self.assertIsNone(snap["outputs"]["exe"])
        self.assertIsNone(snap["outputs"]["exe_bytes"])
        self.assertEqual(snap["outputs"]["object_count"], 0)
        self.assertEqual(snap["units"], [])


class MainTests(unittest.TestCase):
    def _run(self, argv: list[str]) -> tuple[int, str]:
        import contextlib
        import io

        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = bgs.main(argv)
        return rc, buf.getvalue()

    def test_main_writes_sorted_ascii_json_and_summary(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bd = Path(td) / "bd"
            bd.mkdir()
            (bd / "a.d").write_text("o.o: a.h\n", encoding="utf-8")
            (bd / "foo_recomp.c").write_text("x", encoding="utf-8")
            (bd / "foo_recomp_0.c").write_text("x", encoding="utf-8")
            (bd / "o.o").write_bytes(b"1")
            out = Path(td) / "new" / "dir" / "snap.json"
            rc, text = self._run(["--build-dir", str(bd), "--game", "foo", "--out", str(out)])
            raw = out.read_bytes()
        self.assertEqual(rc, 0)
        self.assertIn("1 units, 1 generated chunks, 1 objects", text)
        self.assertIn(str(out), text)
        self.assertTrue(raw.endswith(b"}\n"))
        self.assertNotIn(b"\r", raw)
        doc = json.loads(raw)
        self.assertEqual(doc["game"], "foo")
        self.assertEqual(raw.decode("ascii"), json.dumps(doc, indent=2, sort_keys=True) + "\n")

    def test_main_defaults_output_name_to_game_under_repo_build(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bd = root / "build" / "zed"
            bd.mkdir(parents=True)
            old = bgs.ROOT
            bgs.ROOT = root
            try:
                rc, _ = self._run(["--build-dir", str(bd), "--game", "zed"])
            finally:
                bgs.ROOT = old
            written = root / "build" / "build_graph_snapshot_zed.json"
            self.assertEqual(rc, 0)
            self.assertEqual(json.loads(written.read_text(encoding="ascii"))["game"], "zed")

    def test_main_defaults_to_hst_game_and_build_dir(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "build" / "hst").mkdir(parents=True)
            old = bgs.ROOT
            bgs.ROOT = root
            try:
                self._run([])
            finally:
                bgs.ROOT = old
            doc = json.loads((root / "build" / "build_graph_snapshot_hst.json").read_text(encoding="ascii"))
        self.assertEqual(doc["game"], "hst")
        self.assertTrue(doc["build_dir"].endswith("build/hst"))


if __name__ == "__main__":
    unittest.main()
