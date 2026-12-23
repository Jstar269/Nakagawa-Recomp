# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Unit tests for the private<->public drift classifier."""

from contextlib import redirect_stderr, redirect_stdout
import hashlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import sync_drift_check as drift


EXCLUDED = frozenset({"src/rt/pgd.h", "src/rt/pgf.c"})
GLOBS = ["font/*.pgf"]


def _write(root: Path, rel: str, text: str) -> None:
    path = root / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


class ClassifyTests(unittest.TestCase):
    def _classify(self, export: dict[str, str], public: dict[str, str]) -> dict[str, str]:
        findings = drift.classify(export, public, EXCLUDED, GLOBS)
        return {f["path"]: f["category"] for f in findings}

    def test_identical_paths_are_not_reported(self):
        """Matching content yields no finding for that path (exclusion rows are separate)."""
        result = self._classify({"Makefile": "aa"}, {"Makefile": "aa"})
        self.assertNotIn("Makefile", result)
        self.assertEqual({c for p, c in result.items() if p not in EXCLUDED}, set())

    def test_differing_generic_file_is_drift(self):
        result = self._classify({"Makefile": "aa"}, {"Makefile": "bb"})
        self.assertEqual(result["Makefile"], "GENERIC_DRIFT")

    def test_public_only_allowlisted_doc_is_expected(self):
        path = "docs/PUBLICATION_READINESS.md"
        self.assertIn(path, drift.PUBLIC_ONLY_PATHS)
        result = self._classify({path: "aa"}, {path: "bb"})
        self.assertEqual(result[path], "EXPECTED_PUBLIC_ONLY")

    def test_file_on_public_but_missing_from_export_is_drift(self):
        """Exporting today would delete a file public main has — a regression."""
        result = self._classify({}, {"tools/new_public_fix.py": "bb"})
        self.assertEqual(result["tools/new_public_fix.py"], "GENERIC_DRIFT")

    def test_unclassified_export_only_path_is_unknown(self):
        result = self._classify({"src/rt/surprise.c": "aa"}, {})
        self.assertEqual(result["src/rt/surprise.c"], "UNKNOWN")

    def test_excluded_path_absent_from_both_is_positively_confirmed(self):
        """Absence must be asserted, not merely unobserved, or the leak check is vacuous."""
        findings = drift.classify({}, {}, EXCLUDED, GLOBS)
        categories = {f["path"]: f["category"] for f in findings}
        self.assertEqual(set(categories), EXCLUDED)
        for path in EXCLUDED:
            self.assertEqual(categories[path], "EXPECTED_PRIVATE_EXCLUSION")

    def test_excluded_absence_alone_does_not_fail(self):
        findings = drift.classify({}, {}, EXCLUDED, GLOBS)
        _, failed = drift.render(findings)
        self.assertFalse(failed)

    def test_excluded_path_present_in_export_is_unknown_not_silent(self):
        """The leak case: excluded private material must never pass quietly."""
        result = self._classify({"src/rt/pgd.h": "aa"}, {})
        self.assertEqual(result["src/rt/pgd.h"], "UNKNOWN")

    def test_excluded_glob_present_in_public_is_unknown(self):
        result = self._classify({}, {"font/ltn0.pgf": "aa"})
        self.assertEqual(result["font/ltn0.pgf"], "UNKNOWN")

    def test_public_only_paths_can_differ_or_be_absent_from_export(self):
        """Intentional public wording and regenerated manifests must not block reconciliation."""
        for path in ("README.md", "PUBLIC_EXPORT.json"):
            for export in ({path: "export"}, {}):
                with self.subTest(path=path, export=export):
                    self.assertEqual(self._classify(export, {path: "public"})[path], "EXPECTED_PUBLIC_ONLY")

    def test_excluded_finding_identifies_both_affected_trees(self):
        """The report tells maintainers when both trees need attention."""
        path = "fixture/excluded.txt"
        files = {path: "same"}
        finding, = drift.classify(files, files, frozenset({path}), [])
        self.assertEqual(finding["category"], "UNKNOWN")
        self.assertIn("(export+public)", finding["detail"])

    def test_drift_detail_distinguishes_export_and_public_digests(self):
        """Maintainers can match each displayed prefix to the right tree."""
        path = "fixture.txt"
        export_digest = hashlib.sha256(b"synthetic export").hexdigest()
        public_digest = hashlib.sha256(b"synthetic public").hexdigest()
        finding, = drift.classify({path: export_digest}, {path: public_digest}, frozenset(), [])
        self.assertIn(f"export {export_digest[:12]}", finding["detail"])
        self.assertIn(f"public {public_digest[:12]}", finding["detail"])

    def test_nested_build_output_is_identified_in_export(self):
        """The diagnostic explains why nested build output must be removed."""
        path = "fixture/build/output.txt"
        finding, = drift.classify({path: "synthetic"}, {}, frozenset(), [])
        self.assertEqual(finding["category"], "UNKNOWN")
        self.assertIn("build output", finding["detail"])


class LineEndingTests(unittest.TestCase):
    """The exporter writes host line endings; a git clone applies eol=lf."""

    def test_crlf_and_lf_text_hash_identically(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "crlf.txt").write_bytes(b"alpha\r\nbeta\r\n")
            (root / "lf.txt").write_bytes(b"alpha\nbeta\n")
            self.assertEqual(drift.sha256_file(root / "crlf.txt"), drift.sha256_file(root / "lf.txt"))

    def test_binary_files_are_hashed_byte_exactly(self):
        """A pinned LUT differing only by those bytes must never be equated."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "a.dat").write_bytes(b"\x00\r\n\x01")
            (root / "b.dat").write_bytes(b"\x00\n\x01")
            self.assertNotEqual(drift.sha256_file(root / "a.dat"), drift.sha256_file(root / "b.dat"))

    def test_real_text_difference_still_detected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "a.txt").write_bytes(b"alpha\n")
            (root / "b.txt").write_bytes(b"beta\n")
            self.assertNotEqual(drift.sha256_file(root / "a.txt"), drift.sha256_file(root / "b.txt"))

    def test_digest_is_sha256_of_normalized_content(self):
        """Callers can compare the digest with a SHA-256 of the LF checkout."""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "fixture.txt"
            path.write_bytes(b"synthetic\r\ntext\r\n")
            self.assertEqual(drift.sha256_file(path), hashlib.sha256(b"synthetic\ntext\n").hexdigest())


class IndexTreeTests(unittest.TestCase):
    def test_nested_caches_are_ignored_even_when_build_is_kept(self):
        """Local bookkeeping must not obscure real content differences between trees."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for directory in (".git", "__pycache__", ".ruff_cache"):
                _write(root, f"fixture/{directory}/cached.txt", "cached")
            source = "fixture/source.txt"
            build = "fixture/build/output.txt"
            _write(root, source, "source")
            _write(root, build, "output")

            self.assertEqual(set(drift.index_tree(root)), {source})
            self.assertEqual(set(drift.index_tree(root, keep_build=True)), {source, build})


class RenderTests(unittest.TestCase):
    def test_unknown_findings_fail_closed(self):
        _, failed = drift.render([{"path": "x", "category": "UNKNOWN", "detail": "d"}])
        self.assertTrue(failed)

    def test_generic_drift_fails(self):
        _, failed = drift.render([{"path": "x", "category": "GENERIC_DRIFT", "detail": "d"}])
        self.assertTrue(failed)

    def test_expected_categories_pass(self):
        findings = [
            {"path": "a", "category": "EXPECTED_PUBLIC_ONLY", "detail": "d"},
            {"path": "b", "category": "EXPECTED_PRIVATE_EXCLUSION", "detail": "d"},
        ]
        text, failed = drift.render(findings)
        self.assertFalse(failed)
        self.assertIn("RESULT: OK", text)

    def test_unknown_rows_show_total_and_individual_details(self):
        """The human report gives maintainers both the extent and the cause of unknown findings."""
        findings = [
            {"path": "first.txt", "category": "UNKNOWN", "detail": "first reason"},
            {"path": "second.txt", "category": "UNKNOWN", "detail": "second reason"},
        ]
        text, failed = drift.render(findings)
        self.assertTrue(failed)
        self.assertIn("UNKNOWN: 2", text.splitlines())
        self.assertIn("first.txt: first reason", text)
        self.assertIn("second.txt: second reason", text)


class ExcludedPathLoadingTests(unittest.TestCase):
    def test_export_manifest_is_preferred(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(root, drift.EXPORT_MANIFEST,
                   json.dumps({"excluded_paths": ["src/rt/pgd.h"], "excluded_globs": []}))
            exact, globs = drift.load_excluded_paths(root)
            self.assertIn("src/rt/pgd.h", exact)
            self.assertEqual(globs, [])

    def test_export_manifest_globs_are_applied(self):
        """PUBLIC_EXPORT.json records excluded_globs beside excluded_paths; both apply."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(root, drift.EXPORT_MANIFEST, json.dumps(
                {"excluded_paths": ["src/rt/pgd.h"], "excluded_globs": ["font/*.pgf"]}))
            exact, globs = drift.load_excluded_paths(root)
            self.assertIn("src/rt/pgd.h", exact)
            self.assertTrue(drift.is_excluded("font/x.pgf", exact, globs))

    def test_older_manifest_without_globs_takes_the_profile_globs_and_prefixes(self):
        with tempfile.TemporaryDirectory() as tmp:
            export, source = Path(tmp) / "export", Path(tmp) / "source"
            _write(export, drift.EXPORT_MANIFEST, json.dumps({"excluded_paths": ["src/rt/pgd.h"]}))
            _write(source, drift.PROFILE_PATH, json.dumps(
                {"exclude_paths": [], "exclude_globs": ["font/*.pgf"], "exclude_prefixes": ["private[1]/"]}))
            exact, globs = drift.load_excluded_paths(export, source_root=source)
            self.assertTrue(drift.is_excluded("font/x.pgf", exact, globs))
            self.assertTrue(drift.is_excluded("private[1]/notes.txt", exact, globs))
            self.assertFalse(drift.is_excluded("private1/notes.txt", exact, globs))

    def test_manifest_with_globs_still_takes_the_profile_prefixes(self):
        """public_export.py writes no prefixes, so a manifest's globs never stand alone."""
        with tempfile.TemporaryDirectory() as tmp:
            export, source = Path(tmp) / "export", Path(tmp) / "source"
            _write(export, drift.EXPORT_MANIFEST, json.dumps(
                {"excluded_paths": ["src/rt/pgd.h"], "excluded_globs": ["font/*.pgf"]}))
            _write(source, drift.PROFILE_PATH, json.dumps(
                {"exclude_paths": [], "exclude_globs": [], "exclude_prefixes": ["private[1]/"]}))
            exact, globs = drift.load_excluded_paths(export, source_root=source)
            self.assertTrue(drift.is_excluded("font/x.pgf", exact, globs))
            self.assertTrue(drift.is_excluded("private[1]/notes.txt", exact, globs))
            self.assertFalse(drift.is_excluded("private1/notes.txt", exact, globs))
            findings = drift.classify({"private[1]/notes.txt": "n"}, {"private[1]/notes.txt": "n"},
                                      exact, globs)
            self.assertEqual([f["category"] for f in findings
                              if f["path"] == "private[1]/notes.txt"], ["UNKNOWN"])

    def test_empty_exact_list_keeps_the_recorded_globs(self):
        """An empty excluded_paths beside recorded globs is still the manifest's answer."""
        with tempfile.TemporaryDirectory() as tmp:
            export, source = Path(tmp) / "export", Path(tmp) / "source"
            _write(export, drift.EXPORT_MANIFEST, json.dumps(
                {"excluded_paths": [], "excluded_globs": ["font/*.pgf"]}))
            _write(source, drift.PROFILE_PATH, json.dumps(
                {"exclude_paths": ["other.c"], "exclude_globs": ["profile/*.bin"],
                 "exclude_prefixes": ["private[1]/"]}))
            exact, globs = drift.load_excluded_paths(export, source_root=source)
            self.assertEqual(exact, frozenset())
            self.assertTrue(drift.is_excluded("font/x.pgf", exact, globs))
            self.assertTrue(drift.is_excluded("private[1]/notes.txt", exact, globs))
            self.assertFalse(drift.is_excluded("profile/x.bin", exact, globs))

    def test_empty_exact_list_keeps_the_recorded_globs_without_a_profile(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(root, drift.EXPORT_MANIFEST, json.dumps(
                {"excluded_paths": [], "excluded_globs": ["font/*.pgf"]}))
            exact, globs = drift.load_excluded_paths(root, source_root=root)
            self.assertEqual((exact, globs), (frozenset(), ["font/*.pgf"]))

    def test_manifest_with_nothing_recorded_still_falls_back_to_the_profile(self):
        with tempfile.TemporaryDirectory() as tmp:
            export, source = Path(tmp) / "export", Path(tmp) / "source"
            _write(export, drift.EXPORT_MANIFEST, json.dumps(
                {"excluded_paths": [], "excluded_globs": []}))
            _write(source, drift.PROFILE_PATH, json.dumps(
                {"exclude_paths": ["other.c"], "exclude_globs": ["profile/*.bin"]}))
            exact, globs = drift.load_excluded_paths(export, source_root=source)
            self.assertIn("other.c", exact)
            self.assertTrue(drift.is_excluded("profile/x.bin", exact, globs))

    def test_manifest_that_is_not_a_json_object_is_a_named_error(self):
        for text in ("[]", '"text"', "7", "null"):
            with self.subTest(text=text), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                _write(root, drift.EXPORT_MANIFEST, text)
                with self.assertRaises(ValueError) as caught:
                    drift.load_excluded_paths(root, source_root=root)
                self.assertIn(drift.EXPORT_MANIFEST, str(caught.exception))
                self.assertIn("not a JSON object", str(caught.exception))

    def test_globs_match_the_whole_path_as_the_publication_policy_does(self):
        """Policy.resolve uses fnmatchcase over the whole path, not right-anchored matching."""
        self.assertTrue(drift.is_excluded("font/ltn0.pgf", frozenset(), GLOBS))
        self.assertFalse(drift.is_excluded("tools/font/ltn0.pgf", frozenset(), GLOBS))

    def test_missing_manifest_and_profile_raises(self):
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises((FileNotFoundError, OSError)):
                drift.load_excluded_paths(Path(tmp), source_root=Path(tmp))

    def test_real_profile_lists_the_retired_pgd_and_pgf_paths(self):
        exact, globs = drift.load_excluded_paths(Path(tempfile.gettempdir()) / "nonexistent-export", drift.ROOT)
        self.assertIn("src/rt/pgd.h", exact)
        self.assertIn("src/rt/pgf.c", exact)
        # The public disc PGD reader: a private tree's file at this path is compared, not skipped.
        self.assertNotIn("src/rt/pgd.c", exact)
        self.assertIn("font/*.pgf", globs)

    def test_only_string_list_elements_become_exclusions(self):
        """An incidental scalar or null must not become an exclusion rule or break matching."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for raw_globs, expected_globs in ((["fixtures/*.tmp", None], ["fixtures/*.tmp"]), ("*", [])):
                with self.subTest(raw_globs=raw_globs):
                    _write(root, drift.PROFILE_PATH, json.dumps({
                        "exclude_paths": ["fixture.txt", None],
                        "exclude_globs": raw_globs,
                    }))
                    exact, globs = drift.load_excluded_paths(root / "export", source_root=root)
                    self.assertEqual(exact, frozenset({"fixture.txt"}))
                    self.assertEqual(globs, expected_globs)
                    self.assertFalse(drift.is_excluded("ordinary.txt", exact, globs))

    def test_current_manifest_works_without_a_source_profile(self):
        """An export with recorded paths and globs can be checked outside its source checkout."""
        with tempfile.TemporaryDirectory() as tmp:
            export, source = Path(tmp) / "export", Path(tmp) / "source"
            _write(export, drift.EXPORT_MANIFEST, json.dumps({
                "excluded_paths": ["fixture.txt"], "excluded_globs": ["fixtures/*.tmp"],
            }))
            exact, globs = drift.load_excluded_paths(export, source_root=source)
            self.assertEqual(exact, frozenset({"fixture.txt"}))
            self.assertTrue(drift.is_excluded("fixtures/example.tmp", exact, globs))

    def test_globs_are_case_sensitive_on_every_host(self):
        """A differently cased path must not be treated as excluded by a narrow rule."""
        exact = frozenset()
        globs = ["fixtures/*.tmp"]
        self.assertTrue(drift.is_excluded("fixtures/example.tmp", exact, globs))
        self.assertFalse(drift.is_excluded("Fixtures/example.tmp", exact, globs))


class EndToEndTests(unittest.TestCase):
    """main() over real trees: the leak cases must fail the run, never print RESULT: OK."""

    def _run(self, export: dict[str, str], public: dict[str, str]) -> tuple[int, dict[str, str]]:
        with tempfile.TemporaryDirectory() as tmp:
            export_root, public_root = Path(tmp) / "export", Path(tmp) / "public"
            manifest = json.dumps({"excluded_paths": sorted(EXCLUDED), "excluded_globs": GLOBS})
            for root, files in ((export_root, export), (public_root, public)):
                _write(root, drift.EXPORT_MANIFEST, manifest)
                for rel, text in files.items():
                    _write(root, rel, text)
            out = io.StringIO()
            with redirect_stdout(out):
                code = drift.main(["--export-dir", str(export_root), "--public-dir", str(public_root), "--json"])
        report = json.loads(out.getvalue())
        return code, {f["path"]: f["category"] for f in report["findings"]}

    def test_glob_excluded_font_identical_on_both_sides_is_a_leak(self):
        code, result = self._run({"font/x.pgf": "pgf"}, {"font/x.pgf": "pgf"})
        self.assertEqual(result.get("font/x.pgf"), "UNKNOWN")
        self.assertEqual(code, 1)

    def test_build_output_in_the_export_is_a_leak(self):
        """A local build/ in the public checkout is ignored; one in the export is reported."""
        leaked = "build/demo/demo_recomp_0.c"
        code, result = self._run({leaked: "int x;"}, {leaked: "int x;"})
        self.assertEqual(result.get(leaked), "UNKNOWN")
        self.assertEqual(code, 1)

    def test_local_build_in_the_public_checkout_alone_is_clean(self):
        code, result = self._run({"Makefile": "m"}, {"Makefile": "m", "build/demo/demo.exe": "bin"})
        self.assertNotIn("build/demo/demo.exe", result)
        self.assertEqual(code, 0)

    def _run_with_manifest(self, manifest: str, files: dict[str, str]) -> tuple[int, str, str]:
        with tempfile.TemporaryDirectory() as tmp:
            export_root, public_root = Path(tmp) / "export", Path(tmp) / "public"
            for root in (export_root, public_root):
                _write(root, drift.EXPORT_MANIFEST, manifest)
                for rel, text in files.items():
                    _write(root, rel, text)
            out, err = io.StringIO(), io.StringIO()
            with redirect_stdout(out), redirect_stderr(err):
                code = drift.main(["--export-dir", str(export_root), "--public-dir", str(public_root), "--json"])
        return code, out.getvalue(), err.getvalue()

    def test_glob_excluded_font_is_a_leak_when_the_exact_list_is_empty(self):
        """The glob is one the tracked profile does not carry, so only the manifest can supply it."""
        manifest = json.dumps({"excluded_paths": [], "excluded_globs": ["synthetic/*.held"]})
        code, out, _ = self._run_with_manifest(manifest, {"synthetic/x.held": "held"})
        self.assertEqual(code, 1)
        found = {f["path"]: f["category"] for f in json.loads(out)["findings"]}
        self.assertEqual(found.get("synthetic/x.held"), "UNKNOWN")

    def test_manifest_that_is_not_a_json_object_is_a_usage_error_not_a_traceback(self):
        code, out, err = self._run_with_manifest("[]", {"Makefile": "m"})
        self.assertEqual(code, 2)
        self.assertNotIn("RESULT: OK", out)
        self.assertIn("not a JSON object", err)

    def test_cli_requires_a_public_directory(self):
        """A mistyped checkout path is an input error rather than an empty tree."""
        with tempfile.TemporaryDirectory() as tmp:
            export = Path(tmp) / "export"
            public = Path(tmp) / "missing"
            export.mkdir()
            _write(export, drift.EXPORT_MANIFEST, json.dumps({
                "excluded_paths": ["fixture.txt"], "excluded_globs": [],
            }))
            err = io.StringIO()
            with redirect_stderr(err), redirect_stdout(io.StringIO()):
                code = drift.main(["--export-dir", str(export), "--public-dir", str(public)])
            self.assertEqual(code, 2)
            self.assertIn("--public-dir is not a directory", err.getvalue())

    def test_cli_rejects_invalid_manifest_json(self):
        """A damaged export manifest must be reported instead of silently using other rules."""
        with tempfile.TemporaryDirectory() as tmp:
            export, public = Path(tmp) / "export", Path(tmp) / "public"
            _write(export, drift.EXPORT_MANIFEST, "{")
            public.mkdir()
            out, err = io.StringIO(), io.StringIO()
            with redirect_stdout(out), redirect_stderr(err):
                code = drift.main(["--export-dir", str(export), "--public-dir", str(public)])
            self.assertEqual(code, 2)
            self.assertIn("PUBLIC_EXPORT.json is not valid JSON", err.getvalue())
            self.assertEqual(out.getvalue(), "")

    def test_cli_json_includes_failure_flag(self):
        """JSON consumers can read the same verdict as callers checking the exit status."""
        with tempfile.TemporaryDirectory() as tmp:
            export, public = Path(tmp) / "export", Path(tmp) / "public"
            manifest = json.dumps({"excluded_paths": ["fixture.txt"], "excluded_globs": []})
            _write(export, drift.EXPORT_MANIFEST, manifest)
            _write(public, drift.EXPORT_MANIFEST, manifest)
            argv = ["--export-dir", str(export), "--public-dir", str(public), "--json"]
            for failed in (False, True):
                with self.subTest(failed=failed):
                    if failed:
                        _write(public, "missing-from-export.txt", "synthetic")
                    out = io.StringIO()
                    with redirect_stdout(out):
                        code = drift.main(argv)
                    self.assertEqual(code, int(failed))
                    self.assertIs(json.loads(out.getvalue())["failed"], failed)

    def test_cli_prints_text_report_by_default(self):
        """A caller reading stdout without --json can see why reconciliation failed."""
        with tempfile.TemporaryDirectory() as tmp:
            export, public = Path(tmp) / "export", Path(tmp) / "public"
            _write(export, drift.EXPORT_MANIFEST, json.dumps({
                "excluded_paths": ["fixture.txt"], "excluded_globs": [],
            }))
            _write(public, "missing-from-export.txt", "synthetic")
            out = io.StringIO()
            with redirect_stdout(out):
                code = drift.main(["--export-dir", str(export), "--public-dir", str(public)])
            self.assertEqual(code, 1)
            self.assertIn("missing-from-export.txt:", out.getvalue())
            self.assertIn("RESULT: FAIL", out.getvalue())


if __name__ == "__main__":
    unittest.main()
