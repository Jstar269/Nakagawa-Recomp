# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""`make contrib-check` must route, and must never turn a skip into a pass.

The local fast path is only worth having if it selects the same gates the
hosted workflow would, and only if a gate that could not run is reported as
such.  These tests also pin the failure identifiers the Python gate reports
and the publication findings only a maintainer can clear by regenerating
the controls from the private trusted ledger.
"""

from __future__ import annotations

import ast
from collections.abc import Iterator, Mapping
import contextlib
import dataclasses
from contextlib import contextmanager, redirect_stdout
import io
import json
import math
import os
from pathlib import Path, PurePosixPath
import re
import signal
import subprocess
import sys
import tempfile
from textwrap import dedent
import threading
import time
from types import SimpleNamespace
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))

import contrib_check  # noqa: E402
from makefile_text import read_makefile  # noqa: E402

MAINTAINER_LINE = "PROVENANCE_CONTENT_MISMATCH: tools/thing.py: audited bytes differ"
CONTRIBUTOR_LINE = "POLICY_UNCLASSIFIED: tools/new_thing.py: no explicit disposition"
SUMMARY_LINE = "publication audit: FAIL (2 findings across 748 tracked files, worktree content)"


class _Completed:
    def __init__(self, returncode: int, stdout: str = "", stderr: str = "") -> None:
        self.returncode = returncode
        self.stdout = stdout
        self.stderr = stderr


#: The end of a passing ``unittest -v`` run's stderr: the gate passes a module only with it.
_PASSED = "test_a (tools.test_a.A.test_a) ... ok\n\n" + "-" * 70 + "\nRan 1 test in 0.001s\n\nOK\n"

#: A child that writes "<pid> <count>" to the file it is given four times a second for a minute.
_HEARTBEAT_CHILD = (
    "import os, pathlib, sys, time\n"
    "beat = pathlib.Path(sys.argv[1])\n"
    "for count in range(240):\n"
    "    beat.write_text(f'{os.getpid()} {count}')\n"
    "    time.sleep(0.25)\n"
)


def _heartbeat_stopped(path: Path) -> bool:
    """True when the heartbeat file has not changed for two seconds (eight beats)."""
    beat = path.read_text()
    time.sleep(2)
    return path.read_text() == beat


def _kill_heartbeat(path: Path) -> None:
    """Stop a heartbeat child the gate could not reach (cleanup only)."""
    try:
        pid = int(path.read_text().split()[0])
    except (OSError, ValueError, IndexError):
        return
    if sys.platform == "win32":
        subprocess.run(["taskkill", "/PID", str(pid), "/F"], capture_output=True, check=False)
    else:
        try:
            os.kill(pid, 9)
        except OSError:
            pass


class TestRouting(unittest.TestCase):
    def test_a_shared_tool_pulls_in_its_shared_test_modules(self) -> None:
        modules = contrib_check.python_test_modules(["tools/public_export.py"])
        self.assertIn("tools.test_public_export", modules)
        self.assertIn("tools.test_publish_audit", modules)

    def test_a_changed_test_module_runs_itself(self) -> None:
        self.assertEqual(
            contrib_check.python_test_modules(["tools/test_disc_verify.py"]),
            ["tools.test_disc_verify"],
        )

    def test_a_tool_with_a_companion_test_runs_that_test(self) -> None:
        modules = contrib_check.python_test_modules(["tools/policy_sync.py"])
        self.assertIn("tools.test_publication_policy_gate", modules)

    def test_a_deleted_file_is_not_handed_to_a_gate_that_opens_it(self) -> None:
        """Failing-before: a file the branch deleted went to ruff (E902), unittest (an import error) and
        markdownlint, so a valid deletion failed contrib-check."""
        # The page name is split so that no test module names it: a module naming a changed
        # document is one of its readers and is selected (#3361).
        deleted = ["docs/no_such_page" + ".md", "tools/no_such_tool.py", "tools/test_no_such_tool.py"]
        gate = contrib_check.Gate("x", contrib_check.NOT_RUN)
        # What the checkout's own branch adds under src/ is not part of this change.
        with mock.patch.object(contrib_check, "changed_paths", return_value=deleted), \
                mock.patch.object(contrib_check, "source_set_changes", return_value=[]), \
                mock.patch.object(contrib_check, "ruff_gate", return_value=gate) as ruff, \
                mock.patch.object(contrib_check, "unit_gate", return_value=gate) as unit, \
                mock.patch.object(contrib_check, "markdown_gate", return_value=gate) as markdown, \
                mock.patch.object(contrib_check, "c_gate", return_value=gate), \
                mock.patch.object(contrib_check, "docs_gate", return_value=gate) as docs, \
                mock.patch.object(contrib_check, "purity_gate", return_value=gate), \
                mock.patch.object(contrib_check, "publication_gate", return_value=(gate, gate)), \
                mock.patch("sys.stdout"):
            contrib_check.run("origin/main")
        ruff.assert_called_once_with([])
        unit.assert_called_once_with([], classes={})
        markdown.assert_called_once_with([])
        # The deletion still routes: the documentation check runs over what remains.
        docs.assert_called_once_with(deleted)

    def test_a_module_whose_test_has_another_name_selects_that_test(self) -> None:
        """Failing-before: routing went by basename only, so these selected no test module."""
        for path, module in (
            ("tools/nk_core/disc_expand_tool.py", "tools.test_disc_expand"),
            ("tests/fixtures/cosim/mutate.py", "tools.test_cosim_mutation_gate_outcome"),
        ):
            with self.subTest(path=path):
                self.assertTrue((ROOT / path).is_file())
                self.assertTrue((ROOT / (module.replace(".", "/") + ".py")).is_file())
                self.assertIn(module, contrib_check.python_test_modules([path]))

    def test_a_tool_with_no_test_of_its_own_selects_the_tests_that_use_it(self) -> None:
        """Failing-before (#5963): these three have no test of the same name, so a change to one ran no
        Python test and ended OK."""
        for path, user in (("tools/codegen.py", "tools.test_codegen_continuations"),
                           ("tools/analyze.py", "tools.test_analyze_tailcall"),
                           ("tools/nk_cli.py", "tools.test_nk_core")):
            with self.subTest(path=path):
                self.assertIn(user, contrib_check.python_test_modules([path]))
                readers = contrib_check._tool_readers([path])[path]
                self.assertLessEqual(set(readers.run), set(contrib_check.python_test_modules([path])))
                self.assertTrue(readers.left, "the short list is all of them: this row tests nothing")
                notes = contrib_check.untested_changes([path], contrib_check.python_test_modules([path]))
                self.assertEqual(len(notes), 1, notes)
                self.assertTrue(notes[0].startswith(f"{path}: "), notes)
                for module in readers.left:
                    self.assertIn(module, notes[0])
                data = contrib_check.ci_test_shards.load_weight_data()
                seconds = sum(contrib_check._module_weight(module, data) for module in readers.run)
                self.assertLessEqual(seconds, contrib_check.TOOL_READER_SECONDS)

    def _tool_root(self, scratch: str) -> Path:
        """A checkout whose tools are used by import, by path, by name after -m, through another
        tool, only as sample text, and not at all."""
        root = Path(scratch)
        (root / "tools" / "pkg").mkdir(parents=True)
        for name, text in {
            "maker.py": "", "deep.py": "", "lonely.py": "", "pkg/__init__.py": "", "pkg/part.py": "",
            "wrap.py": "import deep\n", "owned.py": "", "test_owned.py": "import owned\n",
            "test_by_import.py": "import maker\n",
            "test_by_path.py": "TOOL = ROOT / 'tools' / 'maker.py'\n",
            "test_by_module.py": "ARGS = [PYTHON, '-m', 'maker']\n",
            "test_by_folder.py": "TOOL = ROOT / 'tools' / 'pkg' / 'part.py'\n",
            "test_through.py": "import wrap\n",
            "test_prose.py": "NOTE = 'the maker of lonely things'\n",
        }.items():
            (root / "tools" / name).write_text(text, encoding="utf-8")
        return root

    def test_a_reader_by_its_own_import_comes_first_when_time_is_short(self) -> None:
        """The test with the import only in a string is the cheaper one, and there is time for one.
        60 - 4.23 is less than 55.77 in floating point: both tests still run when they fit."""
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            (root / "tools").mkdir()
            for name, text in {"maker.py": "", "test_quoted.py": "CODE = 'import maker'\n",
                               "test_reader.py": "import maker\n"}.items():
                (root / "tools" / name).write_text(text, encoding="utf-8")
            both = ("tools.test_quoted", "tools.test_reader")
            for seconds, quoted, reader, run in ((3, 1.0, 2.0, both), (2, 1.0, 2.0, both[1:]), (60, 4.23, 55.77, both)):
                weights = dict(zip(both, (quoted, reader), strict=True))
                with self.subTest(seconds=seconds), \
                        mock.patch.object(contrib_check, "_module_weight",
                                          side_effect=lambda m, _d, weights=weights: weights[m]), \
                        mock.patch.object(contrib_check, "TOOL_READER_SECONDS", seconds):
                    readers = contrib_check._tool_readers(["tools/maker.py"], root)["tools/maker.py"]
                    self.assertEqual(readers.run, run)

    def test_the_users_of_a_tool_are_found_by_import_and_by_run(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = self._tool_root(scratch)
            expected = {
                "tools/maker.py": ("tools.test_by_import", "tools.test_by_module", "tools.test_by_path"),
                "tools/pkg/part.py": ("tools.test_by_folder",),
                "tools/deep.py": ("tools.test_through",),
                "tools/lonely.py": (),
            }
            found = contrib_check._tool_readers([*expected, "tools/owned.py", "tools/test_owned.py"], root)
            self.assertEqual({path: readers.run for path, readers in found.items()}, expected)
            self.assertFalse(any(readers.left for readers in found.values()))
            # A tool the change deleted still selects the tests that use it.
            (root / "tools" / "maker.py").unlink()
            (root / "tools" / "deep.py").unlink()
            for path in ("tools/maker.py", "tools/deep.py"):
                with self.subTest(deleted=path):
                    self.assertEqual(contrib_check._tool_readers([path], root)[path].run, expected[path])
            with mock.patch.object(contrib_check, "TOOL_READER_SECONDS", 1), \
                    mock.patch.object(contrib_check, "_module_weight", return_value=0.5):
                readers = contrib_check._tool_readers(["tools/maker.py"], root)["tools/maker.py"]
            self.assertEqual(len(readers.run), 2)
            self.assertEqual(sorted(readers.run + readers.left), sorted(expected["tools/maker.py"]))

    def _run_on(self, paths: list[str], root: Path) -> tuple[list[contrib_check.Gate], str]:
        """``main`` over *paths* in *root*, with every gate but the Python step's selection stood in for."""
        gate = contrib_check.Gate("x", contrib_check.NOT_RUN)
        gates: list[contrib_check.Gate] = []

        def unit(modules: list[str], classes: object = None) -> contrib_check.Gate:
            return contrib_check.Gate("python-unittest", contrib_check.PASS) if modules \
                else contrib_check.Gate("python-unittest", contrib_check.NOT_RUN, "no matching test module")

        real_run = contrib_check.run

        def run(base: str) -> list[contrib_check.Gate]:
            gates.extend(real_run(base))
            return gates

        output = io.StringIO()
        with mock.patch.object(contrib_check, "ROOT", root), \
                mock.patch.object(contrib_check, "run", side_effect=run), \
                mock.patch.object(contrib_check, "changed_paths", return_value=paths), \
                mock.patch.object(contrib_check, "source_set_changes", return_value=[]), \
                mock.patch.object(contrib_check, "unit_gate", side_effect=unit), \
                mock.patch.object(contrib_check, "ruff_gate", return_value=gate), \
                mock.patch.object(contrib_check, "c_gate", return_value=gate), \
                mock.patch.object(contrib_check, "markdown_gate", return_value=gate), \
                mock.patch.object(contrib_check, "docs_gate", return_value=gate), \
                mock.patch.object(contrib_check, "purity_gate", return_value=gate), \
                mock.patch.object(contrib_check, "publication_gate", return_value=(gate, gate)), \
                redirect_stdout(output):
            self.assertEqual(contrib_check.main([]), 0)
        return gates, output.getvalue()

    def test_a_change_no_test_covers_is_not_run_by_name(self) -> None:
        """Failing-before (#5963): the end said OK and named nothing."""
        with tempfile.TemporaryDirectory() as scratch:
            root = self._tool_root(scratch)
            gates, text = self._run_on(["tools/lonely.py"], root)
            line = next(gate for gate in gates if gate.name == "python-unittest")
            self.assertEqual(line.status, contrib_check.NOT_RUN)
            self.assertIn("tools/lonely.py", line.detail)
            self.assertIn("NOT CHECKED here, although the change touches it: python-unittest", text)
            # Beside a tool whose tests did run, the untested file still has a line of its own.
            gates, text = self._run_on(["tools/lonely.py", "tools/maker.py", "tools/data.json",
                                        "tools/test_gone.py"], root)
            by_name = {gate.name: gate for gate in gates}
            self.assertEqual(by_name["python-unittest"].status, contrib_check.PASS)
            left = by_name[contrib_check.UNTESTED_GATE]
            self.assertEqual(left.status, contrib_check.NOT_RUN)
            self.assertIn("tools/lonely.py", left.detail)
            self.assertIn("tools/data.json", left.detail)
            self.assertNotIn("tools/maker.py", left.detail)
            self.assertNotIn("tools/test_gone.py", left.detail)
            self.assertIn(f"touches it: {contrib_check.UNTESTED_GATE}", text)
            # A tool all of whose tests ran leaves nothing to say.
            gates, text = self._run_on(["tools/maker.py"], root)
            self.assertNotIn(contrib_check.UNTESTED_GATE, text)
            self.assertNotIn("NOT CHECKED", text)

    def test_a_build_file_or_script_no_test_covers_is_not_run_by_name(self) -> None:
        """Failing-before (#5963): only Python tooling files were named, so a change to a Make fragment
        or a PowerShell tool chose no test and ended OK with no word about it."""
        # The Android app's files are no longer among them: ANDROID_TESTS selects their tests (#5498).
        unseen = ["Makefile", "mk/smoke_gates.mk", "tools/manager.ps1", "CMakeLists.txt",
                  ".devcontainer/Dockerfile", ".github/workflows/ci.yml",
                  "third_party/shade.comp", "third_party/gone.c", "mk/test_gone.py"]
        reported = ["docs/a.md", "PUBLIC_EXPORT.json", "assets/public_provenance_ledger.json",
                    "assets/public_source_profile.json", "src/rt/unit.c", "src/rt/unit.h"]
        with tempfile.TemporaryDirectory() as scratch:
            root = self._tool_root(scratch)
            (root / "src" / "rt").mkdir(parents=True)
            for name in ("unit.c", "unit.h"):
                (root / "src" / "rt" / name).write_text("", encoding="utf-8")
            for path in unseen:
                with self.subTest(path=path):
                    gates, text = self._run_on([path], root)
                    line = next(gate for gate in gates if gate.name == "python-unittest")
                    self.assertEqual(line.status, contrib_check.NOT_RUN)
                    self.assertEqual(line.detail, f"{path}: no test module was chosen for it")
                    self.assertIn("NOT CHECKED here, although the change touches it: python-unittest", text)
            # Beside a file whose tests did run, and beside those another gate reports.
            gates, text = self._run_on([*unseen, *reported, "tools/maker.py"], root)
            by_name = {gate.name: gate for gate in gates}
            self.assertEqual(by_name["python-unittest"].status, contrib_check.PASS)
            self.assertEqual([note.partition(": ")[0] for note in
                              by_name[contrib_check.UNTESTED_GATE].detail.split("; ")], sorted(unseen))
            self.assertIn(f"touches it: {contrib_check.UNTESTED_GATE}", text)
            _gates, text = self._run_on(reported, root)
            self.assertNotIn("NOT CHECKED", text)

    def test_an_unknown_base_is_the_named_stop_not_a_traceback(self) -> None:
        """Failing-before: `git merge-base` exiting non-zero raised CalledProcessError."""
        with self.assertRaises(SystemExit) as raised:
            contrib_check.changed_paths("refs/heads/contrib-check-no-such-base")
        self.assertIn("cannot resolve a merge base with refs/heads/contrib-check-no-such-base",
                      str(raised.exception))

    def test_a_base_with_no_common_ancestor_is_the_named_stop(self) -> None:
        with mock.patch.object(contrib_check, "_git", return_value=_Completed(1)):
            with self.assertRaises(SystemExit) as raised:
                contrib_check.changed_paths("unrelated")
        self.assertIn("no common ancestor", str(raised.exception))

    @staticmethod
    def _git_answers(**answers: _Completed):
        """A ``_git`` stand-in that answers each Git subcommand from *answers*."""
        def fake(*args: str, check: bool = True) -> _Completed:
            return answers[args[0].replace("-", "_")]
        return fake

    def test_a_failed_git_query_is_the_named_stop_not_an_empty_change(self) -> None:
        """Failing-before (#3658): `git status` failing with empty stdout read as nothing uncommitted,
        so contrib-check reported zero changed paths and ended clean; a failed `git diff` was read the
        same way (and with the real check=True surfaced as a traceback)."""
        merge_base = _Completed(0, "a" * 40 + "\n")
        for query, answers, diagnostic in (
            ("git status", {"merge_base": merge_base, "diff": _Completed(0),
                            "status": _Completed(128, "", "fatal: cannot read index\n")},
             "fatal: cannot read index"),
            ("git diff", {"merge_base": merge_base,
                          "diff": _Completed(128, "", "fatal: cannot read tree\n"),
                          "status": _Completed(0)},
             "fatal: cannot read tree"),
        ):
            with self.subTest(query=query):
                output = io.StringIO()
                with mock.patch.object(contrib_check, "_git", side_effect=self._git_answers(**answers)), \
                        mock.patch.object(contrib_check.ci_paths, "classify") as classify, \
                        redirect_stdout(output), self.assertRaises(SystemExit) as raised:
                    contrib_check.main(["--base", "origin/main"])
                message = str(raised.exception.code)
                self.assertIn(f"contrib-check: cannot list the changed paths: {query}", message)
                self.assertIn(diagnostic, message)
                self.assertIn("exited 128", message)
                classify.assert_not_called()   # stopped before routing
                self.assertNotIn("changed path(s)", output.getvalue())
        # A successful empty diff and status still report zero paths.
        with mock.patch.object(contrib_check, "_git", side_effect=self._git_answers(
                merge_base=merge_base, diff=_Completed(0), status=_Completed(0))):
            self.assertEqual(contrib_check.changed_paths("origin/main"), [])

    def test_an_uncommitted_deletion_still_routes(self) -> None:
        """Failing-before (#3658): an unstaged (` D`) or staged (`D `) deletion was dropped from the
        changed paths, so the documentation check and the deleted page's reader tests did not run; a
        committed deletion was already kept."""
        merge_base = _Completed(0, "a" * 40 + "\n")
        for code in (" D", "D ", "AD"):
            with self.subTest(code=code):
                with mock.patch.object(contrib_check, "_git", side_effect=self._git_answers(
                        merge_base=merge_base, diff=_Completed(0),
                        status=_Completed(0, f"{code} docs/guide.md\0 M tools/a.py\0"))):
                    self.assertEqual(contrib_check.changed_paths("origin/main"),
                                     ["docs/guide.md", "tools/a.py"])
        # A rename still names its new path once; its source field is not read as a status entry.
        with mock.patch.object(contrib_check, "_git", side_effect=self._git_answers(
                merge_base=merge_base, diff=_Completed(0),
                status=_Completed(0, "R  docs/new.md\0docs/old.md\0"))):
            self.assertEqual(contrib_check.changed_paths("origin/main"), ["docs/new.md"])
        # Routing gets the deleted page; markdownlint, which opens each file, gets only what exists.
        page = "docs/" + "no_such_deleted_page.md"   # split: no test module names it (#3361)
        gate = contrib_check.Gate("x", contrib_check.NOT_RUN)
        with mock.patch.object(contrib_check, "_git", side_effect=self._git_answers(
                merge_base=merge_base, diff=_Completed(0), status=_Completed(0, f" D {page}\0"))), \
                mock.patch.object(contrib_check, "unit_gate", return_value=gate), \
                mock.patch.object(contrib_check, "markdown_gate", return_value=gate) as markdown, \
                mock.patch.object(contrib_check, "c_gate", return_value=gate), \
                mock.patch.object(contrib_check, "docs_gate", return_value=gate) as docs, \
                mock.patch.object(contrib_check, "purity_gate", return_value=gate), \
                mock.patch.object(contrib_check, "publication_gate", return_value=(gate, gate)), \
                mock.patch.object(contrib_check, "source_set_changes", return_value=[]), \
                mock.patch("sys.stdout"):
            contrib_check.run("origin/main")
        markdown.assert_called_once_with([])
        docs.assert_called_once_with([page])

    def test_a_tools_data_file_selects_the_test_modules_that_name_it(self) -> None:
        """Failing-before: hosted CI routes a changed tools/*.json, *.toml or tools/README.md to
        the Python job (ci_paths._is_python_tool), but python_test_modules mapped it to nothing,
        so python-unittest was NOT_RUN and contrib-check ended OK (audit F-8a1d1877)."""
        modules = contrib_check.python_test_modules(["tools/import_audit_baseline.json"])
        self.assertIn("tools.test_hle_manifest", modules)   # names the path in a string
        self.assertIn("tools.test_hle_sources", modules)    # ROOT / "tools" / "import_audit_baseline.json"
        self.assertIn("tools.test_regen_all", modules)
        self.assertIn("tools.test_tree_lint", contrib_check.python_test_modules(["tools/tree_lint_allow.json"]))
        # Path(__file__).resolve().parent / "README.md" is tools/README.md.
        self.assertIn("tools.test_lint_docs", contrib_check.python_test_modules(["tools/README.md"]))

    def test_a_readme_or_docs_image_change_selects_the_readme_image_tests(self) -> None:
        """Failing-before (#3351): README.md and docs/images/ route as documentation only, so a
        remote image added to the README selected no module and contrib-check missed it."""
        for path in ("README.md", "docs/images/showcase-breakout.gif", "docs/images/brand/og-card-3.png"):
            with self.subTest(path=path):
                self.assertIn("tools.test_readme_images", contrib_check.python_test_modules([path]))
        # The match has edges: tools/README.md, other docs and a sibling directory do not select it.
        # (docs/README.md does: the module names the file name README.md, see #3361.)
        for path in ("docs/SETUP.md", "tools/README.md", "docs/images-old/x.png"):
            with self.subTest(refused=path):
                self.assertNotIn("tools.test_readme_images", contrib_check.python_test_modules([path]))

    def test_a_badge_source_change_selects_the_readme_image_tests(self) -> None:
        """#5553: tools/gen_badges.py draws the README's badges from these pages, and only
        tools.test_readme_images compares the committed badges with them."""
        for path in ("docs/PLATFORMS.md", "docs/RELEASE_NOTES_v0.0.4.md", "docs/RELEASE_NOTES_v9.9.9.md"):
            with self.subTest(path=path):
                self.assertIn("tools.test_readme_images", contrib_check.python_test_modules([path]))

    def test_an_android_app_change_selects_the_android_tests(self) -> None:
        """Failing-before (#5498): a change to only TitleLibrary.java selected no module, so contrib-check
        and the quick run both passed it without the tests that compile it."""
        java = "android/app/src/main/java/io/github/jstar269/nakagawa/TitleLibrary.java"
        self.assertTrue((ROOT / java).is_file())
        both = ["tools.test_android_build", "tools.test_android_toolchain"]
        for path, expected in ((java, both), ("android/app/src/main/AndroidManifest.xml", both[:1]),
                               ("android/app/build.gradle.kts", both[:1])):
            with self.subTest(path=path):
                self.assertEqual(contrib_check.python_test_modules([path]), expected)
                self.assertEqual(contrib_check.ci_paths.classify([path])["run_python"], "true")
        for path in ("androidx/Other.java", "docs/android/Other.java"):
            with self.subTest(refused=path):
                self.assertNotIn(both[0], contrib_check.python_test_modules([path]))

    def test_a_document_change_selects_the_tests_that_read_it(self) -> None:
        """Failing-before (#3361): hosted CI runs the Python suite for a document a tools
        module names (``ci_paths._is_test_read_doc``), but ``python_test_modules`` selected
        nothing for these, so an edit that broke their readers passed contrib-check."""
        readers = {
            "docs/COMPATIBILITY.md": "tools.test_compat_table",
            "docs/ANDROID_DEVELOPMENT.md": "tools.test_android_build",
            "docs/SETUP.md": "tools.test_build_truth",
            "docs/STATUS.md": "tools.test_audit_public_issue_links",
        }
        for path, module in readers.items():
            with self.subTest(path=path):
                self.assertEqual(contrib_check.ci_paths.classify([path])["run_python"], "true")
                self.assertIn(module, contrib_check.python_test_modules([path]))

    def test_synthetic_root_selects_the_tests_that_name_a_document(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fake_root = Path(tmp)
            (fake_root / "tools").mkdir(parents=True)
            (fake_root / "tools" / "test_guide_reader.py").write_text(
                'from pathlib import Path\n'
                'GUIDE = Path(__file__).resolve().parents[1] / "docs" / "GUIDE.md"\n',
                encoding="utf-8",
            )
            # Names OLD_GUIDE.md and GUIDE.mdx only: neither is the file name GUIDE.md.
            (fake_root / "tools" / "test_other_reader.py").write_text(
                'NAMES = ("docs/OLD_GUIDE.md", "GUIDE.mdx")\n', encoding="utf-8",
            )
            # The hosted classifier's own tests name documents as synthetic inputs only.
            (fake_root / "tools" / "test_ci_paths.py").write_text(
                'PATHS = ("docs/GUIDE.md",)\n', encoding="utf-8",
            )
            with mock.patch.object(contrib_check, "ROOT", fake_root):
                for path in ("docs/GUIDE.md", "GUIDE.md", ".\\docs\\GUIDE.md"):
                    with self.subTest(path=path):
                        self.assertEqual(contrib_check.python_test_modules([path]), ["tools.test_guide_reader"])
                # A document no module names, and a non-document of the same name, select nothing.
                self.assertEqual(contrib_check.python_test_modules(["docs/UNREAD.md"]), [])
                self.assertEqual(contrib_check.python_test_modules(["mk/GUIDE.md.in"]), [])

    def test_synthetic_root_selects_the_readers_of_a_tools_data_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fake_root = Path(tmp)
            (fake_root / "tools").mkdir(parents=True)
            for name in ("demo.json", "demo.toml", "README.md", "unread.json"):
                (fake_root / "tools" / name).write_text("{}\n", encoding="utf-8")
            (fake_root / "tools" / "test_demo_reader.py").write_text(
                'from pathlib import Path\n'
                'ROOT = Path(__file__).resolve().parent.parent\n'
                'DATA = ROOT / "tools" / "demo.json"\n'
                'CONFIG = "tools/demo.toml"\n'
                'INDEX = Path(__file__).resolve().parent / "README.md"\n',
                encoding="utf-8",
            )
            # Names tools/demo.json only in its docstring and a comment, and other README files.
            (fake_root / "tools" / "test_demo_docs.py").write_text(
                '"""Mentions tools/demo.json in prose only."""\n'
                'from pathlib import Path\n'
                'ROOT = Path(__file__).resolve().parent.parent\n'
                'DOC = ROOT / "docs" / "README.md"\n'
                'NEAR = Path(__file__).resolve().parent.parent / "README.md"\n'
                '# tools/demo.toml\n',
                encoding="utf-8",
            )
            with mock.patch.object(contrib_check, "ROOT", fake_root):
                for path in ("tools/demo.json", "tools/demo.toml", "tools/README.md"):
                    with self.subTest(path=path):
                        self.assertEqual(contrib_check.python_test_modules([path]), ["tools.test_demo_reader"])
                self.assertEqual(contrib_check.python_test_modules(["tools/unread.json"]), [])
                with mock.patch.dict(
                    contrib_check.TOOLS_DATA_TEST_EXCLUSIONS,
                    {"tools.test_demo_reader": "synthetic exclusion"},
                ):
                    self.assertEqual(contrib_check.python_test_modules(["tools/demo.json"]), [])

    def test_documentation_and_build_files_select_no_python_module(self) -> None:
        self.assertEqual(
            # A document no tools module names; its name is split so that this module does
            # not name it either (#3361 selects the readers of a named one).
            contrib_check.python_test_modules(
                ["docs/NATIVE_PLAYER_IMPLEMENTATION" + "_PROGRESS.md", "Makefile", "mk/build_common.mk"]
            ),
            [],
        )

    def test_routing_uses_the_hosted_classifier(self) -> None:
        """The local selection must come from tools/ci_paths, not a second copy."""
        source = (ROOT / "tools" / "contrib_check.py").read_text(encoding="utf-8")
        self.assertIn("ci_paths.classify", source)
        self.assertNotIn("def _is_docs", source)
        self.assertNotIn("def _is_native", source)


def _derive_source_test_pairs(root: Path) -> dict[str, set[str]]:
    """Independently derive ``(source_path -> {tools.test_*})`` pairs from test sources.

    Scans every ``tools/test_*.py`` AST for literal paths that exist under
    ``src/`` or ``tests/native/`` (string literals, ``Path`` ``/`` joins with
    directory-variable resolution, ``Path``/``os.path.join``/``joinpath`` calls,
    and inline ``#include "<unit>.c/.inc"`` directives).
    """
    existing: set[str] = set()
    by_basename: dict[str, list[str]] = {}
    for base in ("src", "tests/native"):
        base_dir = root / base
        if not base_dir.is_dir():
            continue
        for dirpath, _dirnames, filenames in os.walk(base_dir):
            rel_dir = Path(dirpath).relative_to(root).as_posix()
            for filename in filenames:
                rel_path = f"{rel_dir}/{filename}"
                existing.add(rel_path)
                by_basename.setdefault(filename, []).append(rel_path)

    include_re = re.compile(r'#\s*include\s*"([^"]+)"')

    def norm(raw: str) -> str:
        s = raw.replace("\\", "/").strip("/")
        while s.startswith("./"):
            s = s[2:]
        return s

    def anchor(joined: str) -> str | None:
        for prefix in ("src", "tests/native"):
            if joined == prefix:
                return prefix
            marker = prefix + "/"
            if joined.startswith(marker):
                return joined
            pos = joined.find("/" + marker)
            if pos != -1:
                return joined[pos + 1:]
        return None

    def div_path(node: ast.BinOp, env: dict[str, str]) -> str | None:
        parts: list[str] = []
        cur: ast.AST = node
        while isinstance(cur, ast.BinOp) and isinstance(cur.op, ast.Div):
            if isinstance(cur.right, ast.Constant) and isinstance(cur.right.value, str):
                parts.append(cur.right.value)
            else:
                return None
            cur = cur.left
        if isinstance(cur, ast.Constant) and isinstance(cur.value, str):
            parts.append(cur.value)
        elif isinstance(cur, ast.Name) and cur.id in env:
            parts.append(env[cur.id])
        elif isinstance(cur, ast.Attribute) and cur.attr in env:
            parts.append(env[cur.attr])
        parts.reverse()
        return anchor("/".join(norm(p) for p in parts if p))

    def call_path(node: ast.Call, env: dict[str, str]) -> str | None:
        fn = node.func
        base: str | None = None
        if isinstance(fn, ast.Attribute) and fn.attr == "joinpath":
            if isinstance(fn.value, ast.Name) and fn.value.id in env:
                base = env[fn.value.id]
            elif isinstance(fn.value, ast.BinOp) and isinstance(fn.value.op, ast.Div):
                base = div_path(fn.value, env)
        elif isinstance(fn, ast.Attribute) and fn.attr == "join":
            pass
        elif isinstance(fn, ast.Name) and fn.id in {"Path", "PurePosixPath", "PurePath"}:
            pass
        else:
            return None
        parts: list[str] = [base] if base else []
        for idx, arg in enumerate(node.args):
            if isinstance(arg, ast.Constant) and isinstance(arg.value, str):
                parts.append(arg.value)
            elif isinstance(arg, ast.Name) and arg.id in env:
                parts.append(env[arg.id])
            elif idx == 0 and base is None:
                continue
            else:
                return None
        if not parts:
            return None
        return anchor("/".join(norm(p) for p in parts if p))

    pairs: dict[str, set[str]] = {}
    for test_file in sorted((root / "tools").glob("test_*.py")):
        if not test_file.is_file():
            continue
        module = f"tools.{test_file.stem}"
        text = test_file.read_text(encoding="utf-8")
        if "src" not in text and "tests" not in text and "#include" not in text:
            continue
        tree = ast.parse(text, filename=str(test_file))
        docs: set[int] = set()
        for node in ast.walk(tree):
            if isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef)):
                if node.body and isinstance(node.body[0], ast.Expr):
                    val = node.body[0].value
                    if isinstance(val, ast.Constant) and isinstance(val.value, str):
                        docs.add(id(val))
        env: dict[str, str] = {}
        assigns = [n for n in ast.walk(tree) if isinstance(n, ast.Assign) and len(n.targets) == 1]
        for _ in range(2):
            for assign in assigns:
                target = assign.targets[0]
                name = (
                    target.id if isinstance(target, ast.Name)
                    else target.attr if isinstance(target, ast.Attribute)
                    else None
                )
                if not name:
                    continue
                resolved: str | None = None
                if isinstance(assign.value, ast.BinOp) and isinstance(assign.value.op, ast.Div):
                    resolved = div_path(assign.value, env)
                elif isinstance(assign.value, ast.Call):
                    resolved = call_path(assign.value, env)
                elif isinstance(assign.value, ast.Constant) and isinstance(assign.value.value, str):
                    cand = norm(assign.value.value)
                    if cand in {"src", "tests/native"} or cand.startswith(("src/", "tests/native/")):
                        resolved = cand
                if resolved:
                    env[name] = resolved
        for node in ast.walk(tree):
            if isinstance(node, ast.Constant) and isinstance(node.value, str):
                if id(node) in docs:
                    continue
                literal = norm(node.value)
                if literal in existing:
                    pairs.setdefault(literal, set()).add(module)
                if "#include" in node.value:
                    for match in include_re.finditer(node.value):
                        inc = match.group(1).replace("\\", "/")
                        if inc.endswith((".c", ".inc")):
                            matches = by_basename.get(inc, [])
                            if len(matches) == 1:
                                pairs.setdefault(matches[0], set()).add(module)
            elif isinstance(node, ast.BinOp) and isinstance(node.op, ast.Div):
                div_resolved = div_path(node, env)
                if div_resolved and div_resolved in existing:
                    pairs.setdefault(div_resolved, set()).add(module)
            elif isinstance(node, ast.Call):
                call_resolved = call_path(node, env)
                if call_resolved and call_resolved in existing:
                    pairs.setdefault(call_resolved, set()).add(module)
    return pairs


class TestImportedHelperSelection(unittest.TestCase):
    """A test that reads a source through a ``tools/`` helper it imports is selected for it (#4071).

    #4071 changed tools/gate_stub.c and src/rt/driver.c; ``test_native_gate_stub_link`` and
    ``test_insn_trace`` link the gate's driver from those files through ``codegen_gate`` (the second
    through ``psp_oracle.insn_trace``), named in neither test, so the selection missed both and the
    landing batch failed on them."""

    def _root(self, scratch: str) -> Path:
        root = Path(scratch)
        for folder in ("src/rt", "tools/pkg"):
            (root / folder).mkdir(parents=True)
        (root / "src" / "rt" / "driver.c").write_text("int main(void) { return 0; }\n", encoding="utf-8")
        (root / "src" / "rt" / "other.c").write_text("int other;\n", encoding="utf-8")
        (root / "tools" / "gate_stub.c").write_text("int stub;\n", encoding="utf-8")
        (root / "tools" / "build_gate.py").write_text(
            "import os\n"
            "ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))\n"
            "def build():\n"
            "    rt = os.path.join(ROOT, 'src', 'rt')\n"
            "    return [os.path.join(rt, 'driver.c'), os.path.join(ROOT, 'tools', 'gate_stub.c')]\n",
            encoding="utf-8")
        (root / "tools" / "pkg" / "__init__.py").write_text("", encoding="utf-8")
        (root / "tools" / "pkg" / "trace.py").write_text("import build_gate\n", encoding="utf-8")
        (root / "tools" / "test_direct.py").write_text("import build_gate  # noqa\n", encoding="utf-8")
        (root / "tools" / "test_through_pkg.py").write_text(
            "from pkg import (\n    trace,\n)\n", encoding="utf-8")
        (root / "tools" / "test_unrelated.py").write_text(
            "import os\nNAME = 'driver.c is mentioned, not used'\n", encoding="utf-8")
        return root

    def test_a_source_a_helper_compiles_selects_the_tests_that_import_it(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = self._root(scratch)
            # The tree readers TREE_READER_TESTS declares for src/ are selected too; only the
            # synthetic modules are this test's subject.
            synthetic = {"tools.test_direct", "tools.test_through_pkg", "tools.test_unrelated"}

            def selected(path: str) -> list[str]:
                return [module for module in contrib_check.python_test_modules([path]) if module in synthetic]

            with mock.patch.object(contrib_check, "ROOT", root):
                expected = ["tools.test_direct", "tools.test_through_pkg"]
                self.assertEqual(selected("src/rt/driver.c"), expected)
                self.assertEqual(selected("tools/gate_stub.c"), expected)
                # A source no helper reads selects nothing; the helper's whole module runs.
                self.assertEqual(selected("src/rt/other.c"), [])
                selection = contrib_check.python_test_selection(["src/rt/driver.c"])
                self.assertEqual({module: selection[module] for module in synthetic & set(selection)},
                                 dict.fromkeys(expected))
                with mock.patch.dict(contrib_check.SOURCE_TEST_EXCLUSIONS, {"tools.test_direct": "synthetic"}):
                    self.assertEqual(selected("src/rt/driver.c"), ["tools.test_through_pkg"])
                    self.assertEqual(selected("tools/gate_stub.c"), ["tools.test_through_pkg"])

    def test_module_import_can_inherit_tests_by_discovery(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = self._root(scratch)
            (root / "tools/test_shared.py").write_text(dedent("""\
                import unittest
                class TestShared(unittest.TestCase):
                    def test_read(self):
                        open("src/rt/other.c")
                """), encoding="utf-8")
            (root / "tools/test_user.py").write_text(dedent("""\
                from tools import test_shared
                from unittest import TestCase
                for cls in vars(test_shared).values():
                    if isinstance(cls, type) and issubclass(cls, TestCase):
                        class Variant(cls):
                            pass
                """), encoding="utf-8")
            self.assertIn("tools.test_user", contrib_check._source_tests_for_paths(["src/rt/other.c"], root))

    def test_an_import_is_found_however_it_is_written(self) -> None:
        for written in ("from tools import (  # shared fixtures\n    test_shared,\n)\n",
                        "from tools import (\n    other,  # one (or two)\n    test_shared)\n",
                        "from tools import \\\n    test_shared\n",
                        "if True: from tools import test_shared\n",
                        "import os; from tools import test_shared\n",
                        "MARK = '#'; from tools import test_shared\n",
                        "MARK = '#'; from tools import \\\n    test_shared\n",
                        "MARK = '#'; from tools import (  # shared fixtures\n    test_shared,\n)\n",
                        "from tools import(test_shared,)\n",
                        "from tools import \\\n    (\n        test_shared,\n    )\n",
                        "from \\\n    tools \\\n    import test_shared\n",
                        "from tools" + " " * 300 + "import test_shared\n",
                        # The hash is inside a string that began on an earlier line.
                        'MARK = """\n# setup"""; from tools import test_shared\n',
                        "MARK = '\\\n# setup'; from tools import test_shared\n",
                        # A string that starts like an import must not take the real one with it.
                        'HINT = "Usage: from tools import ("\nfrom tools import test_shared\n\n'
                        'class Variant(test_shared.TestShared):\n    pass\n'):
            with self.subTest(written=written):
                wanted = ["other", "test_shared"] if "other" in written else ["test_shared"]
                quick = {name for source, names in contrib_check._imported_names(written)
                         if source == "tools" for name in names}
                self.assertLessEqual(set(wanted), quick)
                real = contrib_check._real_imports(written)
                assert real is not None
                self.assertEqual([names for module, names in real if module == "tools"], [tuple(wanted)])
        # Python's names have letters that "\\w" leaves out, and a form feed is a space.
        for written in ("from tools.maker import \u2118\n", "import \u0928\u093e\u092e, ma\u00b7ker as made\n",
                        "from ma\u00b7ker import \u0928\u093e\u092e\n", "from tools.maker import \f(answer)\n",
                        "from\ftools.maker\fimport\f(\f# of 6\n  answer\f)\n"):
            with self.subTest(written=written):
                quick_pairs = {(source, name) for source, names in contrib_check._imported_names(written)
                               for name in names}
                for source, listed in contrib_check._real_imports(written) or ():
                    self.assertLessEqual({(source, name) for name in listed}, quick_pairs)
                self.assertTrue(contrib_check._real_imports(written))
        # Code that a test hands to another Python counts too.
        for written in ("CODE = \"import sys; sys.path.insert(0, 'tools'); import maker; print(maker.answer)\"\n",
                        'CODE = """\nimport sys\nimport maker\n"""\n',
                        "CODE = 'import sys\\nimport maker\\nprint(maker.answer)'\n",
                        "CODE = '# setup\\nimport maker'\n",
                        'CODE = dedent("""\n    from tools import maker\n    print({value} {value})\n    """)\n'):
            with self.subTest(written=written):
                self.assertIn("maker", [name for _, names in contrib_check._imported_names(written) for name in names])
                self.assertNotIn("maker", str(contrib_check._real_imports(written)))
        self.assertIsNone(contrib_check._real_imports("not Python: import maker\n"))
        # The module counts when a test fills in the name, and strip() takes a no-break space away.
        self.assertIn(("tools.maker", []), contrib_check._imported_names('CODE = f"""\nfrom tools.maker import {name}\n"""\n'))
        self.assertIn(("", ["tools.maker"]), contrib_check._imported_names('CODE = """\nimport tools.maker\u00a0\n""".strip()\n'))
        # A comment does not go on at its backslash, so the import below it is one of its own.
        for comment in ("# from old_package \\\n", "x = 1  # it's from old_package \\\n"):
            with self.subTest(comment=comment):
                self.assertIn(("", ["tools.maker"]), contrib_check._imported_names(comment + "import tools.maker\n"))
        # A commented list costs no time: an earlier search tried every way to divide the hashes.
        began = time.perf_counter()
        self.assertEqual(contrib_check._imported_names(
            "# from tools import (\n#     maker,\n# )\n" + "#" * 40 + "\nimport unittest\n"), [("", ["unittest"])])
        self.assertLess(time.perf_counter() - began, 1.0)
        # The quick search never misses a statement that the parser finds.
        for module in sorted((ROOT / "tools").glob("*.py"))[::9]:
            text = module.read_text(encoding="utf-8")
            quick = {(source, name) for source, names in contrib_check._imported_names(text) for name in names}
            self.assertEqual([(source, name) for source, names in contrib_check._real_imports(text) or ()
                              for name in names if (source, name) not in quick], [], module.name)
        reader = ROOT / "tools" / "test_app_identity.py"
        self.assertIn(str(ROOT / "tools" / "build_installer.py"), contrib_check._import_targets(
            ROOT / "tools", reader, reader.read_text(encoding="utf-8")))
        with tempfile.TemporaryDirectory() as scratch:
            root = self._root(scratch)
            (root / "tools/test_shared.py").write_text(dedent("""\
                import unittest
                helper = True
                class TestShared(unittest.TestCase):
                    def test_read(self):
                        open("src/rt/other.c")
                """), encoding="utf-8")
            (root / "tools/test_user.py").write_text(dedent("""\
                from tools.test_shared import helper
                if helper: from tools.test_shared import *
                """), encoding="utf-8")
            self.assertIn("tools.test_user", contrib_check._source_tests_for_paths(["src/rt/other.c"], root))

    def test_an_import_in_a_string_adds_a_test_and_replaces_none(self) -> None:
        """A string with an import can be code for another Python or only an example, and an import after
        something else on its line can be one that never runs, so the test that imports the tool through
        another one stays selected beside both."""
        with tempfile.TemporaryDirectory() as scratch:
            root = self._root(scratch)
            for name, text in {
                "maker.py": "answer = 41\n",
                "wrap.py": "from tools.maker import answer\n",
                "test_read.py": "from tools import wrap\n",
                "test_syntax.py": "import ast\nTREE = ast.parse('import maker')\n",
                "test_types.py": "from typing import TYPE_CHECKING\nif TYPE_CHECKING: from tools import maker\n",
            }.items():
                (root / "tools" / name).write_text(text, encoding="utf-8")
            self.assertEqual(contrib_check._tool_users("tools/maker.py", root),
                             {"tools.test_read", "tools.test_syntax", "tools.test_types"})
            (root / "tools" / "test_direct_user.py").write_text("from tools import maker\n", encoding="utf-8")
            for cached in (contrib_check._test_module_texts, contrib_check._imported_helpers):
                getattr(cached, "cache_clear", lambda: None)()
            self.assertEqual(contrib_check._tool_users("tools/maker.py", root),
                             {"tools.test_direct_user", "tools.test_syntax", "tools.test_types"})

    def test_importing_a_fixture_does_not_run_unrelated_test_methods(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = self._root(scratch)
            (root / "tools" / "test_shared.py").write_text(dedent("""\
                import unittest

                def fixture():
                    return "src/rt/driver.c"

                class TestOther(unittest.TestCase):
                    def test_other(self):
                        open("src/rt/other.c")

                class TestUsed(unittest.TestCase):
                    def test_used(self):
                        open("src/rt/used.c")
                """), encoding="utf-8")
            (root / "tools" / "helper.py").write_text("from test_shared import TestUsed\n", encoding="utf-8")
            (root / "tools" / "test_user.py").write_text(
                "import helper\nfrom test_shared import fixture\n", encoding="utf-8")
            self.assertIn("tools.test_user", contrib_check._source_tests_for_paths(["src/rt/driver.c"], root))
            self.assertIn("tools.test_user", contrib_check._source_tests_for_paths(["src/rt/used.c"], root))
            self.assertEqual(contrib_check._source_tests_for_paths(["src/rt/other.c"], root), {"tools.test_shared"})

    def test_a_deleted_source_selects_the_tests_that_read_it(self) -> None:
        """Failing-before (#5963): the search knew only the files on disk, so a deleted one had no reader."""
        with tempfile.TemporaryDirectory() as scratch:
            root = self._root(scratch)
            for name, text in {
                "test_names.py": "SOURCE = 'src/rt/driver.c'\n",
                "test_joins.py": "SOURCE = ROOT / 'src' / 'rt' / 'driver.c'\n",
                "test_includes.py": "HARNESS = '#include \"driver.c\"'\n",
            }.items():
                (root / "tools" / name).write_text(text, encoding="utf-8")
            readers = {"tools.test_direct", "tools.test_through_pkg", "tools.test_names", "tools.test_joins",
                       "tools.test_includes"}
            # Deleted before the first search, which would else answer from its cache.
            (root / "src" / "rt" / "driver.c").unlink()
            self.assertEqual(contrib_check._source_tests_for_paths(["src/rt/driver.c"], root), readers)
            self.assertEqual(contrib_check._source_tests_for_paths(["src/rt/never_named.c"], root), set())

    def test_a_moved_source_selects_the_tests_that_read_its_old_name(self) -> None:
        """Failing-before (#5963): a rename is listed under its new name only."""
        gate = contrib_check.Gate("x", contrib_check.NOT_RUN)
        old, new = "src/rt/driver.c", "src/rt/driver_moved.c"
        with mock.patch.object(contrib_check, "changed_paths", return_value=[new]), \
                mock.patch.object(contrib_check, "source_set_changes", return_value=[old, new]), \
                mock.patch.object(contrib_check, "ruff_gate", return_value=gate), \
                mock.patch.object(contrib_check, "unit_gate", return_value=gate) as unit, \
                mock.patch.object(contrib_check, "c_gate", return_value=gate), \
                mock.patch.object(contrib_check, "purity_gate", return_value=gate), \
                mock.patch.object(contrib_check, "publication_gate", return_value=(gate, gate)), \
                mock.patch("sys.stdout"):
            contrib_check.run("origin/main")
        self.assertIn("tools.test_native_gate_stub_link", unit.call_args.args[0])

    def test_the_4071_change_selects_the_gate_driver_tests(self) -> None:
        for path in ("tools/gate_stub.c", "src/rt/driver.c", "src/rt/recomp.c"):
            with self.subTest(path=path):
                modules = contrib_check.python_test_modules([path])
                self.assertIn("tools.test_native_gate_stub_link", modules)
                self.assertIn("tools.test_insn_trace", modules)

    def test_imports_are_read_from_every_form(self) -> None:
        names = contrib_check._imported_names(
            "import a.b as c, d\n"
            "    from .e import f, g as h\n"
            "from tools import (\n    i,\n    j,\n)\n"
            "x = 1  # import nothing\n")
        self.assertEqual(names, [("", ["a.b", "d"]), (".e", ["f", "g"]), ("tools", ["i", "j"])])


class TestRegistrySelection(unittest.TestCase):
    """A change to a test module this tool's registries name selects the registry test (#4443).

    #4443 added a class to tools/test_production_smoke.py, which ``NARROWABLE_MODULES`` reviews;
    ``tools.test_contrib_check`` failed its every-class-is-reviewed check in the landing batch,
    and nothing selected it for the change."""

    def test_a_listed_module_selects_the_registry_test(self) -> None:
        self.assertIn("tools.test_production_smoke", contrib_check.NARROWABLE_MODULES)
        modules = contrib_check.python_test_modules(["tools/test_production_smoke.py"])
        self.assertIn(contrib_check.REGISTRY_TEST, modules)
        for name in sorted(contrib_check.TREE_READER_HOSTED_ONLY):
            with self.subTest(module=name):
                path = "tools/" + name.split(".")[1] + ".py"
                self.assertIn(contrib_check.REGISTRY_TEST, contrib_check.python_test_modules([path]))

    def test_an_unlisted_module_does_not(self) -> None:
        registry = (ROOT / "tools" / "contrib_check.py").read_text(encoding="utf-8")
        unlisted = sorted(path.name for path in (ROOT / "tools").glob("test_*.py")
                          if f'"tools.{path.stem}"' not in registry and f'"tools.{path.stem}.' not in registry
                          and path.stem != "test_contrib_check")
        self.assertTrue(unlisted)
        self.assertNotIn(contrib_check.REGISTRY_TEST, contrib_check.python_test_modules([f"tools/{unlisted[0]}"]))
        # Only a test module counts: the registry's own name in another file does not.
        self.assertNotIn(contrib_check.REGISTRY_TEST,
                         contrib_check._registry_tests_for_paths(["docs/tools.test_production_smoke.md"]))

    def test_a_changed_module_that_lists_folders_runs_the_drift_check_alone(self) -> None:
        """A new glob is named before the push (#3934), without the minutes the whole registry test takes."""
        drift = contrib_check.TREE_READER_TEST
        self.assertTrue(TestTreeReadersAreDeclared.test_every_tree_reader_is_declared_or_hosted_only)
        self.assertEqual(drift, f"{contrib_check.REGISTRY_TEST}.{TestTreeReadersAreDeclared.__name__}")
        self.assertIn("sched_invariants", contrib_check.TREE_READER_DECLARED_SCANS)
        self.assertEqual(contrib_check.python_test_modules(["tools/test_sched_invariants.py"]),
                         [drift, "tools.test_sched_invariants"])
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools").mkdir()
            (root / "tools" / "contrib_check.py").write_text(
                'NARROWABLE_MODULES = {"tools.test_listed": 1}\n\n'
                'TREE_READER_DECLARED_SCANS: dict = {\n    "gone": {"folder": ()},\n}\n\n'
                'TREE_READER_HOSTED_ONLY = {"tools.test_hosted": "9 s hosted"}\n', encoding="utf-8")
            for name, text in (("test_globs", "FOUND = list(FOLDER.glob('*'))\n"), ("test_plain", "X = 1\n"),
                               ("test_listed", "FOUND = list(FOLDER.glob('*'))\n"), ("test_hosted", "X = 1\n"),
                               ("helper", "COMMAND = ['git', 'ls-files', 'src']\n"), ("quiet", "X = 1\n")):
                (root / "tools" / f"{name}.py").write_text(text, encoding="utf-8")
            for name, selected in (
                    ("test_globs", {drift}), ("test_plain", set()), ("helper", {drift}), ("quiet", set()),
                    ("test_gone", {drift}),  # deleted, and still declared
                    ("test_listed", {contrib_check.REGISTRY_TEST}), ("test_hosted", {contrib_check.REGISTRY_TEST})):
                with self.subTest(module=name):
                    self.assertEqual(contrib_check._registry_tests_for_paths([f"tools/{name}.py"], root), selected)


class TestTreeReadersAreDeclared(unittest.TestCase):
    """The checkout against the tree-reader tables, in a class of its own so that a changed ``tools/`` module
    that lists folders can run it alone (``contrib_check.TREE_READER_TEST``)."""

    def test_every_tree_reader_is_declared_or_hosted_only(self) -> None:
        """A module that globs a src/ or tests/native/ folder is selected by a TREE_READER_TESTS key
        for every folder it lists, or is left to hosted CI with its reason; every other glob whose folder the
        text does not tell is declared; no entry is stale."""
        self.assertEqual(contrib_check.tree_reader_drift(), [])
        for module, reason in contrib_check.TREE_READER_HOSTED_ONLY.items():
            with self.subTest(module=module):
                self.assertRegex(reason, r"\d s hosted", f"{module}: give the reason and the hosted weight")
                self.assertIn(module, contrib_check.python_test_modules([f"tools/{module.removeprefix('tools.')}.py"]))


class TestGlobsAreFollowedOrNamed(unittest.TestCase):
    """A glob in a test module is followed to the folder it lists, or the drift check names it (#3934, #4228)."""

    PREAMBLE = (
        "from pathlib import Path\n"
        "ROOT = Path(__file__).resolve().parents[1]\n"
        "RT = ROOT / 'src' / 'rt'\n"
        "CORE = ROOT / 'src' / 'core'\n")

    #: Each lists src/rt and src/core, and the text says so.
    FOLLOWED = {
        "a comprehension": "FOUND = [path for folder in (RT, CORE) for path in folder.glob('*.c')]\n",
        "a loop over a tuple constant": """\
            FOLDERS = (RT, CORE)
            for folder in FOLDERS:
                list(folder.glob('*.c'))
            """,
        "an alias of the folder": """\
            first = RT
            second = first.parent / 'core'
            FOUND = [*first.glob('*.c'), *second.glob('*.c')]
            """,
        "an alias of the method": """\
            first, = RT.glob('*.c')
            read = CORE.glob
            read('*.c')
            """,
        "a name with two values": """\
            folder = RT
            if ROOT.is_dir():
                folder = CORE
            list(folder.glob('*.c'))
            """,
        "a loop name bound again in the body": """\
            for folder in (RT,):
                if folder.is_dir():
                    folder = CORE
                list(folder.glob('*.c'))
            """,
        "a function that reads a loop name later": """\
            for folder in (RT,):
                later = lambda: list(folder.glob('*.c'))
            folder = CORE
            later()
            """,
        "attributes": """\
            class T:
                core = CORE

                def setUp(self):
                    self.rt = RT

                def test(self):
                    return [*self.rt.glob('*.c'), *self.core.glob('*.c')]
            """,
        "a walrus": """\
            folder = RT
            FOUND = [(folder := CORE) for _ in range(1)]
            list(folder.glob('*.c'))
            """,
        "a class's names in a loop of its body": """\
            rt = ROOT / 'tools'

            class T:
                rt = RT
                FOUND = []
                for core in (CORE,):
                    FOUND += [*rt.glob('*.c'), *core.glob('*.c')]
            """,
        "a class's names in a comprehension of its body": """\
            rt = core = ROOT / 'tools'

            class T:
                rt = RT
                core = CORE
                FOUND = [path for path in rt.glob('*.c')], [path for path in core.glob('*.c')]
            """,
        "an attribute as the loop's name": """\
            class T:
                def test(self):
                    for self.folder in (RT, CORE):
                        list(self.folder.glob('*.c'))
            """,
    }

    #: Each lists src/rt and src/core in a way the text does not tell for sure, with the text before ``.glob``.
    NAMED = {
        "enumerate": ("folder", """\
            for _, folder in enumerate((RT, CORE)):
                list(folder.glob('*.c'))
            """),
        "map over a function": ("folder", "FOUND = list(map(lambda folder: list(folder.glob('*.c')), (RT, CORE)))\n"),
        "map over the method": ("Path", "FOUND = list(map(Path.glob, (RT, CORE), ('*.c', '*.c')))\n"),
        "a list filled in place": ("folder", """\
            FOLDERS = [RT]
            FOLDERS.append(CORE)
            for folder in FOLDERS:
                list(folder.glob('*.c'))
            """),
        "a list filled through an alias": ("folder", """\
            FOLDERS = [RT]
            ALIAS = FOLDERS
            ALIAS.append(CORE)
            for folder in FOLDERS:
                list(folder.glob('*.c'))
            """),
        "a list filled through a loop variable (#4228)": ("folder", """\
            A = [RT]
            B = [RT]
            for group in (A, B):
                group.append(CORE)
            for folder in A:
                list(folder.glob('*.c'))
            """),
        "a list filled through a dict": ("folder", """\
            FOLDERS = {}
            for folder in (RT, CORE):
                FOLDERS.setdefault('c', []).append(folder)
            FOUND = [path for folder in FOLDERS['c'] for path in folder.glob('*.c')]
            """),
        "a tuple that grows": ("folder", """\
            FOLDERS = (RT,)
            FOLDERS += (CORE,)
            for folder in FOLDERS:
                list(folder.glob('*.c'))
            """),
        "a tuple with a starred part": ("folder", """\
            MORE = [CORE]
            for folder in (RT, *MORE):
                list(folder.glob('*.c'))
            """),
        "a dict of folders": ("folder", """\
            FOLDERS = {'rt': RT, 'core': CORE}
            for folder in FOLDERS.values():
                list(folder.glob('*.c'))
            """),
        "a loop over pairs": ("folder", """\
            for folder, pattern in ((RT, '*.c'), (CORE, '*.h')):
                list(folder.glob(pattern))
            """),
        "unpacking": ("second", """\
            first, second = RT, CORE
            FOUND = [*first.glob('*.c'), *second.glob('*.c')]
            """),
        "a parameter": ("folder", """\
            def listed(folder):
                return list(folder.glob('*.c'))
            FOUND = [*listed(RT), *listed(CORE)]
            """),
        "a parameter with a default": ("folder", """\
            def listed(folder=RT):
                return list(folder.glob('*.c'))
            FOUND = [*listed(), *listed(CORE)]
            """),
        "a function's result": ("folder('core')", """\
            def folder(name):
                return ROOT / 'src' / name
            FOUND = [*folder('rt').glob('*.c'), *folder('core').glob('*.c')]
            """),
        "a name another function sets": ("folder", """\
            folder = RT
            def move():
                global folder
                folder = CORE
            move()
            list(folder.glob('*.c'))
            """),
        "a computed folder name": ("ROOT / 'src' / name", """\
            for name in sorted(['rt', 'core']):
                list((ROOT / 'src' / name).glob('*.c'))
            """),
        "a computed pattern at the root": ("ROOT", """\
            for name in ('rt', 'core'):
                list(ROOT.glob('src/' + name + '/*.c'))
            """),
        "a match capture": ("second", """\
            match (RT, CORE):
                case (first, second):
                    FOUND = [*first.glob('*.c'), *second.glob('*.c')]
            """),
        "a field of an object": ("FOLDERS.core", """\
            from types import SimpleNamespace
            FOLDERS = SimpleNamespace(rt=RT, core=CORE)
            FOUND = [*FOLDERS.rt.glob('*.c'), *FOLDERS.core.glob('*.c')]
            """),
        "a folder of another module": ("paths.CORE", """\
            import paths
            FOUND = [*RT.glob('*.c'), *paths.CORE.glob('*.c')]
            """),
        "an import that is bound again": ("folder", """\
            try:
                from paths import RT as folder
            except ImportError:
                folder = CORE
            list(folder.glob('*.c'))
            """),
        "a name that import * can bind": ("folder", """\
            folder = RT
            from paths import *
            list(folder.glob('*.c'))
            """),
        "a dataclass field": ("self.folder", """\
            import dataclasses

            @dataclasses.dataclass
            class Lister:
                folder: Path = RT

                def listed(self):
                    return list(self.folder.glob('*.c'))
            FOUND = [*Lister().listed(), *Lister(CORE).listed()]
            """),
        "a pattern that ends in a slash": ("folder", """\
            def folders(folder):
                return list(folder.glob('r*/'))
            FOUND = folders(ROOT / 'src')
            """),
        "the method by its name": ("getattr(folder, 'glob')", """\
            for folder in (RT, CORE):
                getattr(folder, 'glob')('*.c')
            """),
        "the glob module": ("glob", """\
            import glob
            FOUND = [*glob.glob(str(RT / '*.c')), *glob.glob(str(CORE / '*.c'))]
            """),
        "the glob module's function": ("glob", """\
            from glob import glob
            FOUND = [*glob(str(RT / '*.c')), *glob(str(CORE / '*.c'))]
            """),
    }

    def shape_root(self, body: str, module: str = "test_shape.py") -> Path:
        """A checkout whose one test module is the preamble and *body*, with a source file in each folder."""
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        for name in ("src/rt/a.c", "src/core/b.c", "src/core/b.h", "tests/native/c.c", "docs/d.md"):
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_text("", encoding="utf-8")
        (root / "tools").mkdir()
        (root / "tools" / module).write_text(self.PREAMBLE + dedent(body), encoding="utf-8")
        return root

    def scans(self, root: Path) -> set[tuple[str, str, bool]]:
        return set(contrib_check.tree_reading_modules(root).get("tools.test_shape", frozenset()))

    def named(self, root: Path) -> dict[str, str]:
        """What the drift check says of each glob it could not follow, by the text before ``.glob``."""
        return {owner: glob for owner, glob in contrib_check.unfollowed_globs(root).get("tools.test_shape", []) if glob}

    def test_a_folder_the_text_tells_is_followed(self) -> None:
        for shape, body in self.FOLLOWED.items():
            with self.subTest(shape=shape):
                root = self.shape_root(body)
                self.assertEqual(
                    {folder for folder, _pattern, _recursive in self.scans(root)}, {"src/rt", "src/core"})
                self.assertEqual(self.named(root), {})

    def test_every_other_glob_is_named(self) -> None:
        """Most of these gave no finding before: the folder they miss was read, and nothing said so."""
        hosted = {"tools.test_shape": "9 s hosted"}
        for shape, (owner, body) in self.NAMED.items():
            with self.subTest(shape=shape):
                root = self.shape_root(body)
                named = self.named(root)
                self.assertIn(owner, named, "this glob is not named, and src/rt or src/core may be missing from "
                                            f"what it was followed to: {sorted(self.scans(root))}")
                self.assertRegex(named[owner], r"^tools/test_shape\.py:\d+: .*glob.* \(.+\)$")
                problems = "\n".join(contrib_check.tree_reader_drift(root, {"src/": ("tools.test_shape",)}, {}))
                self.assertIn(f"{named[owner]}: write the folder where it is listed, or say what {owner!r} lists in "
                              "TREE_READER_DECLARED_SCANS['shape']", problems)
                # Declared, it counts as the module's own scan; a module left to hosted CI needs no declaration.
                declared = {"shape": dict.fromkeys(named, (("src", "*.c", True),))}
                self.assertEqual(contrib_check.tree_reader_drift(
                    root, {"src/": ("tools.test_shape",)}, {}, declared), [])
                self.assertNotIn("DECLARED", "\n".join(contrib_check.tree_reader_drift(root, {}, hosted)))

    def test_a_folder_outside_the_source_trees_is_not_named(self) -> None:
        for shape, body in {
            "a folder of the checkout": "list((ROOT / 'tools').glob('*'))\nlist(ROOT.glob('docs/*'))\n",
            "the root's own entries": "list(ROOT.glob('*'))\nlist((ROOT / 'tests').glob('*.c'))\n",
            "a folder that is not there": "list((ROOT / 'src' / 'gone').glob('*'))\n",
            "an absolute path": "list(Path('/etc').glob('*'))\n",
            "a temporary folder": """\
                import scratch_dir
                import tempfile

                class T:
                    def setUp(self):
                        self.tmp = Path(tempfile.mkdtemp()).resolve()
                        self.made = tempfile.TemporaryDirectory()
                        self.entered = Path(self.enterContext(scratch_dir.TemporaryDirectory()))

                    def test(self):
                        with tempfile.TemporaryDirectory() as tmp:
                            tmp = Path(tmp)
                            copy = tmp / 'src' / 'rt'
                            return [*copy.glob('*'), *self.tmp.glob('*'), *Path(self.made.name).rglob('*'),
                                    *(self.entered / 'src').rglob('*')]
                """,
            "a pattern that no source name matches": """\
                def listed(folder, name):
                    return [*folder.rglob('*.json'), *folder.glob(f'{name}.exe')]
                """,
        }.items():
            with self.subTest(shape=shape):
                root = self.shape_root(body)
                self.assertEqual((self.scans(root), self.named(root)), (set(), {}))

    def test_a_folder_above_a_source_tree_reaches_it(self) -> None:
        trees = {("src", "*.c", True), ("tests/native", "*.c", True)}
        for glob, scans in {
            "ROOT.rglob('*.c')": trees,
            "ROOT.glob('**/*.c')": trees,
            "ROOT.glob('*/rt/*.c')": trees,
            "(ROOT / 'tests').rglob('*.c')": {("tests/native", "*.c", True)},
            "ROOT.glob('src/rt/*.c')": {("src/rt", "*.c", False)},
            r"ROOT.glob('src\\rt\\*.c')": {("src/rt", "*.c", False)},
            "(ROOT / 'tools').glob('../src/rt/*.c')": {("src/rt", "*.c", False)},
            "Path('src/rt').glob('*.c')": {("src/rt", "*.c", False)},
        }.items():
            with self.subTest(glob=glob):
                root = self.shape_root(f"list({glob})\n")
                self.assertEqual((self.scans(root), self.named(root)), (scans, {}))

    def test_two_loops_with_one_name_keep_apart(self) -> None:
        root = self.shape_root("""\
            for folder in (RT,):
                list(folder.glob('*.c'))
            for folder in sorted([CORE]):
                list(folder.glob('*.h'))
            """)
        self.assertEqual(self.scans(root), {("src/rt", "*.c", False)})
        self.assertEqual(list(self.named(root)), ["folder"])
        self.assertIn("'*.h'", self.named(root)["folder"])

    def test_a_name_built_from_itself_is_named_when_it_moves(self) -> None:
        root = self.shape_root("""\
            folder = RT
            folder = folder.parent
            list(folder.glob('*'))
            same = CORE
            same = Path(same)
            list(same.glob('*.c'))
            """)
        self.assertEqual(self.scans(root), {("src/rt", "*", False), ("src/core", "*.c", False)})
        self.assertEqual(list(self.named(root)), ["folder"])

    def test_a_declaration_covers_only_the_glob_it_names(self) -> None:
        root = self.shape_root("""\
            def listed(first, second):
                return [*first.glob('*.c'), *second.glob('*.c')]
            """)
        table = {"src/": ("tools.test_shape",)}
        declared: dict[str, dict[str, tuple[tuple[str, str, bool], ...]]] = {
            "shape": {"first": (("src/rt", "*.c", False),), "gone": ()}}
        self.assertEqual(contrib_check.tree_reader_drift(root, table, {}, declared), [
            "tools/test_shape.py:6: second.glob('*.c') (second is a parameter): write the folder where it is listed, "
            "or say what 'second' lists in TREE_READER_DECLARED_SCANS['shape']",
            "TREE_READER_DECLARED_SCANS says what 'gone' lists in tools/test_shape.py, which has no such glob of an "
            "unclear folder"])

    def test_the_table_names_no_module_as_one_a_gate_runs(self) -> None:
        """Hosted CI sends a change to a test module that a tool names whole through the native and Windows jobs
        (``ci_paths._is_unexecuted_test``)."""
        source = (ROOT / "tools" / "contrib_check.py").read_text(encoding="utf-8")
        table, end, _rest = source.partition("\nTREE_READER_DECLARED_SCANS: ")[2].partition("\n}\n")
        self.assertTrue(end)
        self.assertEqual(re.findall(r"\btest_\w+", table), [])
        for name in contrib_check.TREE_READER_DECLARED_SCANS:
            self.assertTrue((ROOT / "tools" / f"test_{name}.py").is_file(), name)

    def test_a_module_left_to_hosted_ci_tells_all_it_lists_or_nothing(self) -> None:
        """``hosted_tree_readers`` leaves it out of a change that touches nothing it is declared to list."""
        root = self.shape_root("""\
            def listed(folder):
                return [*folder.glob('*.c'), *CORE.glob('*.c')]
            """)
        hosted = {"tools.test_shape": "9 s hosted"}
        rt, core = ("src/rt", "*.c", False), ("src/core", "*.c", False)
        self.assertEqual(contrib_check.tree_reader_drift(root, {}, hosted, {}), [])
        self.assertEqual(contrib_check.tree_reader_drift(root, {}, hosted, {"shape": {"folder": (rt, core)}}), [])
        self.assertEqual(contrib_check.tree_reader_drift(root, {}, hosted, {"shape": {"folder": (rt,)}}), [
            f"tools.test_shape lists {core} beside what TREE_READER_DECLARED_SCANS tells of it; add it there"])


class TestScanFactsStore(unittest.TestCase):
    """The drift check reads only the modules whose text changed since its last run."""

    TEXT = "from pathlib import Path\nlist(Path('src/rt').glob('*.c'))\n\ndef f(d):\n    return d.glob('*.h')\n"

    def setUp(self) -> None:
        self.path = Path(self.enterContext(tempfile.TemporaryDirectory())) / "build" / "facts.json"

    def read(self, *texts: str) -> tuple[list[object], int]:
        """The facts of *texts* through a new store, saved, with how many of them it had to read."""
        store = contrib_check._FactsStore(self.path)
        with mock.patch.object(contrib_check, "_module_facts", wraps=contrib_check._module_facts) as read:
            facts = [store.facts(text, "test_x") for text in texts]
        store.save()
        return facts, read.call_count

    def test_an_unchanged_module_is_read_once(self) -> None:
        first, reads = self.read(self.TEXT, self.TEXT)
        self.assertEqual((reads, first[0]), (1, contrib_check._module_facts(self.TEXT, "test_x")))
        self.assertEqual([path.name for path in self.path.parent.iterdir()], ["facts.json"])
        self.assertEqual(self.read(self.TEXT, self.TEXT), (first, 0))
        # A changed text is read, the others are not, and the old text's facts go.
        self.assertEqual(self.read(self.TEXT + "X = 1\n")[1], 1)
        self.assertEqual(self.read(self.TEXT)[1], 1)

    def test_a_file_that_does_not_fit_is_written_anew(self) -> None:
        facts, _reads = self.read(self.TEXT)
        good = self.path.read_text(encoding="utf-8")
        [digest] = json.loads(good)["modules"]
        for damage in ("", good[:-9], "[]", "{}", json.dumps({**json.loads(good), "key": "another version"}),
                       json.dumps({**json.loads(good), "modules": {digest: [[]]}}),
                       json.dumps({**json.loads(good), "modules": {digest: None}})):
            with self.subTest(damage=damage[:40]):
                self.path.write_text(damage, encoding="utf-8")
                self.assertEqual(self.read(self.TEXT), (facts, 1))
                self.assertEqual(self.read(self.TEXT), (facts, 0))

    def test_a_folder_that_cannot_be_written_is_no_failure(self) -> None:
        self.path = self.path.parent.with_suffix(".txt") / "facts.json"
        self.path.parent.write_text("a file in the folder's place", encoding="utf-8")
        self.assertEqual([self.read(self.TEXT)[1], self.read(self.TEXT)[1]], [1, 1])

    def test_only_the_checkout_keeps_its_facts(self) -> None:
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (root / "tools").mkdir()
        (root / "tools" / "test_x.py").write_text(self.TEXT, encoding="utf-8")
        self.assertEqual(list(contrib_check.unfollowed_globs(root)), ["tools.test_x"])
        self.assertEqual([path.name for path in root.iterdir()], ["tools"])


class TestSourceFileTestSelection(unittest.TestCase):
    """Changing a ``tests/native/`` or ``src/`` file must select the Python tests that exercise it."""

    derived_pairs: dict[str, set[str]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.derived_pairs = _derive_source_test_pairs(ROOT)

    def test_dispatch_isolation_selftest_selects_dispatch_call_boundary(self) -> None:
        modules = contrib_check.python_test_modules(["tests/native/dispatch_isolation_selftest.c"])
        self.assertIn("tools.test_dispatch_call_boundary", modules)
        self.assertIn("tools.test_dispatch_c", modules)
        self.assertIn("tools.test_analyzer_span_scope", modules)
        self.assertIn("tools.test_title_runtime_config", modules)
        self.assertIn("tools.test_trace_window_probe", modules)

    def test_every_literal_source_path_in_test_modules_is_selected_or_excluded(self) -> None:
        self.assertTrue(self.derived_pairs, "expected literal src/ or tests/native/ references in tools/test_*.py")
        missed: list[tuple[str, str]] = []
        leaked_excluded: list[tuple[str, str]] = []
        for source_path, expected_modules in sorted(self.derived_pairs.items()):
            selected = set(contrib_check.python_test_modules([source_path]))
            for module in sorted(expected_modules):
                if module in contrib_check.SOURCE_TEST_EXCLUSIONS:
                    if module in selected:
                        leaked_excluded.append((source_path, module))
                elif module not in selected:
                    missed.append((source_path, module))
        self.assertEqual(
            missed,
            [],
            f"contrib_check.python_test_modules missed {len(missed)} (source, test) pair(s): {missed[:10]}",
        )
        self.assertEqual(
            leaked_excluded,
            [],
            f"excluded test modules were still selected by source changes: {leaked_excluded[:10]}",
        )

    def test_source_test_exclusions_are_valid_documented_and_non_stale(self) -> None:
        referenced_modules = {mod for mods in self.derived_pairs.values() for mod in mods}
        for module, reason in contrib_check.SOURCE_TEST_EXCLUSIONS.items():
            with self.subTest(module=module):
                self.assertTrue(module.startswith("tools.test_"), f"{module} is not a tools.test_* name")
                rel = f"tools/{module.removeprefix('tools.')}.py"
                self.assertTrue((ROOT / rel).is_file(), f"{module} does not exist at {rel}")
                self.assertTrue(reason.strip(), f"{module} exclusion has an empty reason")
                self.assertIn(
                    module,
                    referenced_modules,
                    f"{module} is in SOURCE_TEST_EXCLUSIONS but no longer references any src/ or tests/native/ path",
                )
                # Direct edits to an excluded test module itself must still run that module.
                self.assertIn(module, contrib_check.python_test_modules([rel]))

    def test_a_class_of_an_excluded_module_that_names_the_file_runs(self) -> None:
        """tools.test_production_smoke was left out whole for its time, so nobody saw its check of
        gegpu_present fail for a changed ge_gpu.c: one class, a tenth of a second."""
        for path, entry in (
                ("src/rt/gpu_sdl3vk/ge_gpu.c", "tools.test_production_smoke.TestPresenterContract"),
                ("src/player/ui/scr_about.c", "tools.test_production_smoke.TestProductStatusCopy"),
                ("src/ui/nk_ui_input.c", "tools.test_lint_docs.TestAccessibilityInputGuide"),
                ("src/core/nk_psp_aes.c", "tools.test_provenance_ledger.EditorConfigImportByteTests")):
            with self.subTest(path=path):
                self.assertIn(entry, contrib_check.python_test_modules([path]))
        # The module itself, edited in the same change, runs whole and not one class again.
        both = contrib_check.python_test_modules(["src/rt/gui.c", "tools/test_production_smoke.py"])
        self.assertIn("tools.test_production_smoke", both)
        self.assertNotIn("tools.test_production_smoke.TestPresenterContract", both)

    def test_every_class_of_an_excluded_module_that_names_a_source_runs_or_is_a_sample(self) -> None:
        entries: set[str] = set()
        for module in contrib_check.SOURCE_TEST_EXCLUSIONS:
            path = ROOT / f"tools/{module.removeprefix('tools.')}.py"
            text = path.read_text(encoding="utf-8")
            scopes = contrib_check._module_source_scopes(ROOT, path, text)
            naming = {scope for scope, found in scopes.items() if scope and found}
            samples = set(contrib_check.SAMPLE_PATH_CLASSES.get(module, ()))
            with self.subTest(module=module):
                self.assertEqual(sorted(samples - naming), [], "listed as a sample but names no source file")
            for scope in naming - samples:
                entries.add(f"{module}.{scope}")
                with self.subTest(module=module, scope=scope):
                    for source in sorted(scopes[scope]):
                        self.assertIn(f"{module}.{scope}", contrib_check.python_test_modules([source]))
        self.assertEqual(sorted(set(contrib_check.SAMPLE_PATH_CLASSES) - set(contrib_check.SOURCE_TEST_EXCLUSIONS)), [])
        # unittest must find tests under each name: a mixin would run none.
        for entry in sorted(entries):
            with self.subTest(entry=entry):
                module, _, name = entry.rpartition(".")
                tree = ast.parse((ROOT / f"tools/{module.removeprefix('tools.')}.py").read_text(encoding="utf-8"))
                node = next(n for n in tree.body if isinstance(n, ast.ClassDef) and n.name == name)
                self.assertTrue(any(contrib_check._TESTCASE_BASES.search(ast.unparse(b)) for b in node.bases), entry)

    def test_a_new_class_that_names_a_source_runs_without_an_entry(self) -> None:
        excluded = "tools.test_dco_policy"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "src" / "rt").mkdir(parents=True)
            (root / "tools").mkdir()
            (root / "src" / "rt" / "gui.c").write_text("", encoding="utf-8")
            (root / "tools" / "test_dco_policy.py").write_text(dedent("""\
                import unittest

                class TestGovernanceSurfaces(unittest.TestCase):
                    SAMPLE = "src/rt/gui.c"

                class NewReader(unittest.TestCase):
                    def test_it(self):
                        open("src/rt/gui.c").close()
                """), encoding="utf-8")
            self.assertEqual(contrib_check._excluded_module_classes(["src/rt/gui.c"], root), {f"{excluded}.NewReader"})
            self.assertEqual(contrib_check._excluded_module_classes(["src/rt/other.c", "docs/x.md"], root), set())

    def test_a_header_selects_the_quick_tests_that_compile_a_source_including_it(self) -> None:
        def module(source: str, body: str = "subprocess.run(['gcc', SOURCE])") -> str:
            return dedent(f"""\
                from pathlib import Path
                import subprocess
                import unittest
                SOURCE = Path(__file__).resolve().parents[1] / "src" / "rt" / "{source}"

                class T(unittest.TestCase):
                    def test_it(self):
                        {body}
                """)

        weights = {"test_quick": 0.5, "test_slow": contrib_check.INCLUDE_READER_SECONDS + 1.0, "test_other": 0.5,
                   "test_reads": 0.5}
        data = dataclasses.replace(contrib_check.ci_test_shards.load_weight_data(), weights=weights, split=())
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, text in (
                    ("src/rt/a.c", '#include "a.h"\n'), ("src/rt/a.h", '#  include "sub/deep.h"\n#include "loop.h"\n'),
                    ("src/rt/loop.h", '#include "a.h"\n'), ("src/core/sub/deep.h", ""), ("src/rt/b.c", '#include <a.h>\n'),
                    ("tools/test_quick.py", module("a.c")), ("tools/test_slow.py", module("a.c")),
                    ("tools/test_other.py", module("b.c")), ("tools/test_unmeasured.py", module("a.c")),
                    ("tools/test_reads.py", module("a.c", "SOURCE.read_text()").replace("import subprocess\n", ""))):
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text(text, encoding="utf-8")
            with mock.patch.object(contrib_check.ci_test_shards, "load_weight_data", return_value=data):
                # Included by a.c, by a header it includes (found in another folder), and in a circle.
                for path in ("src/rt/a.h", "src/core/sub/deep.h", "src/rt/loop.h"):
                    with self.subTest(path=path):
                        self.assertEqual(contrib_check._include_reader_tests([path], root), {"tools.test_quick"})
                # The source itself is found by its name (_source_tests_for_paths), not here.
                self.assertEqual(contrib_check._include_reader_tests(["src/rt/a.c", "docs/x.md"], root), set())
        self.assertIn("tools.test_pgf_writer", contrib_check.python_test_modules(["src/rt/recomp.h"]))

    def test_the_tree_readers_run_locally_are_quick(self) -> None:
        """TREE_READER_TESTS run for every file of a tree, so each is measured, and in seconds."""
        data = contrib_check.ci_test_shards.load_weight_data()
        for module in {entry for entries in contrib_check.TREE_READER_TESTS.values() for entry in entries
                       if entry.count(".") == 1}:
            with self.subTest(module=module):
                self.assertIn(module.removeprefix("tools."), data.weights)
                self.assertLessEqual(contrib_check._module_weight(module, data), 15)

    def test_a_module_left_out_for_its_time_is_named(self) -> None:
        """A change it reads, itself or through a helper, leaves it to hosted CI in the output, but does not
        add it to the quick checks (test_a_module_left_out_for_its_time_takes_no_other_modules_place)."""
        self.assertLessEqual(set(contrib_check.HOSTED_FOR_TIME), set(contrib_check.SOURCE_TEST_EXCLUSIONS))
        for path in ("src/rt/gpu_sdl3vk/ge_gpu.c", "src/rt/hle_power.c"):
            with self.subTest(path=path):
                chosen = contrib_check.python_test_modules([path])
                self.assertIn("tools.test_production_smoke", contrib_check.modules_left_to_hosted([path], chosen))
                self.assertNotIn("tools.test_production_smoke", contrib_check.hosted_tree_readers([path], chosen))
        self.assertNotIn("tools.test_production_smoke", contrib_check.modules_left_to_hosted(
            ["src/rt/gpu_sdl3vk/ge_gpu.c"], ["tools.test_production_smoke"]))

    def test_an_excluded_module_naming_a_file_outside_a_class_is_named(self) -> None:
        body = "class T(unittest.TestCase):\n    def test_it(self):\n        self.assertTrue(USED)\n"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "src" / "rt").mkdir(parents=True)
            (root / "tools").mkdir()
            for name in ("a.c", "b.c"):
                (root / "src" / "rt" / name).write_text("", encoding="utf-8")
            for name in ("test_lint_docs", "test_other"):  # the first is in SOURCE_TEST_EXCLUSIONS
                (root / "tools" / f"{name}.py").write_text(
                    f'import unittest\nUSED = "src/rt/a.c"\n\n\n{body}', encoding="utf-8")
            self.assertEqual(contrib_check.modules_left_to_hosted(["src/rt/a.c"], [], root), ["tools.test_lint_docs"])
            self.assertEqual(contrib_check.modules_left_to_hosted(["src/rt/b.c"], [], root), [])
            self.assertEqual(contrib_check.modules_left_to_hosted(["src/rt/a.c"], ["tools.test_lint_docs"], root), [])

    def test_selection_stays_focused_on_affected_modules(self) -> None:
        all_test_modules = list((ROOT / "tools").glob("test_*.py"))
        selected = contrib_check.python_test_modules(["tests/native/dispatch_isolation_selftest.c"])
        self.assertGreater(len(selected), 0)
        self.assertLess(len(selected), len(all_test_modules) / 10)
        # A file no module names and no TREE_READER_TESTS key matches selects nothing.
        self.assertEqual(
            contrib_check.python_test_modules(["tests/fuzzers/nonexistent_unreferenced_file.txt"]),
            [],
        )
        # A runtime change stays focused (review of #3706: a one-line src/rt/ace.c change had grown
        # from 6 modules to 20): the modules that name the file, plus the declared cheap tree
        # readers, never every module that reads the tree.
        cheap = {module for modules in contrib_check.TREE_READER_TESTS.values() for module in modules}
        for path in ("src/rt/ace.c", "src/rt/zz_new_unit.c", "tests/native/zz_new_selftest.c"):
            with self.subTest(path=path):
                selected = contrib_check.python_test_modules([path])
                self.assertLess(len(selected), len(all_test_modules) / 10)
                naming = contrib_check._source_tests_for_paths([path], ROOT)
                self.assertLessEqual(set(selected) - naming, cheap)

    def test_screen_id_sources_select_the_ui_number_checks(self) -> None:
        """PlayerUiIdSourceTests stands among the window tests; a change to what it reads selects it alone."""
        tests = "tests.native.test_player_ui.PlayerUiIdSourceTests"
        for path in ("src/player/ui/new.c", "src/player/ui/scr_new.h", "src/rt/overlay/new.c", "src/rt/overlay/new.h",
                     "src/player/player_ui_test.h", "src/player/ui/player_ui_nk.h", "src/ui/nk_ui.h"):
            with self.subTest(path=path):
                selected = contrib_check.python_test_modules([path])
                self.assertIn(tests, selected)
                self.assertNotIn("tests.native.test_player_ui", selected)
        for path in ("src/player/ui/new.h", "src/player/ui/sub/new.c", "src/rt/overlay/sub/new.h"):
            with self.subTest(path=path):
                self.assertNotIn(tests, contrib_check.python_test_modules([path]))

    def test_a_runtime_change_selects_the_declared_tree_readers(self) -> None:
        """tools/test_env_registry.py names no runtime file: it walks src/rt and globs the native
        selftests, so a new SR_* read there must still select it (#3609).  tools/test_hle_sources.py
        reads src/rt/hle*.c through hle_sources.unlisted_hle_files(), so a new HLE file selects it
        (review of #3706)."""
        for path in ("src/rt/zz_new_unit.c", "src/rt/ace.c", "src/rt/gpu_sdl3vk/zz_new_unit.c",
                     "tests/native/zz_new_selftest.c"):
            with self.subTest(path=path):
                self.assertIn("tools.test_env_registry", contrib_check.python_test_modules([path]))
        for path in ("tests/native/zz_new_helper.c", "tests/native/sub/zz_new_selftest.c"):
            with self.subTest(path=path):
                self.assertNotIn("tools.test_env_registry", contrib_check.python_test_modules([path]))
        self.assertIn("tools.test_hle_sources", contrib_check.python_test_modules(["src/rt/hle_zz_r3706.c"]))
        for path in ("src/rt/zz_new_unit.c", "src/rt/sub/hle_zz_r3706.c"):
            with self.subTest(path=path):
                self.assertNotIn("tools.test_hle_sources", contrib_check.python_test_modules([path]))
        # The cheap guards that read every src/ file, and the AGENTS.md Section 5 egress scan as one
        # class of a module left to hosted CI (review of #3706).
        guards = {"tools.test_failure_codes", "tools.test_fsr3_port", "tools.test_workspace_paths",
                  "tools.test_prereq_fetcher.TestNetworkEgressAllowlist", "tools.test_platform_seam",
                  "tools.test_third_party_notices"}
        for path in ("src/rt/zz_new_unit.c", "src/player/zz_new.c", "src/core/sub/zz_new.h"):
            with self.subTest(path=path):
                self.assertLessEqual(guards, set(contrib_check.python_test_modules([path])))
        # Of these only tools.test_failure_codes reads the native tests: the PSP records they cite have a row.
        self.assertEqual(guards & set(contrib_check.python_test_modules(["tests/native/zz_new_selftest.c"])),
                         {"tools.test_failure_codes"})
        # tools/test_dispatch_fatal_policy.py walks src/rt and src/core through one loop name, and names
        # neither new file (second review of #3706: only its flat src/rt/*.c glob was seen).
        for path in ("src/core/zz_new.c", "src/core/sub/zz_new.h", "src/rt/zz_new.h", "src/rt/sub/zz_new.c"):
            with self.subTest(path=path):
                self.assertIn("tools.test_dispatch_fatal_policy", contrib_check.python_test_modules([path]))
        self.assertNotIn("tools.test_dispatch_fatal_policy", contrib_check.python_test_modules(["src/player/zz_new.c"]))
        # The #3320 setjmp scan of src/rt/*.[ch]: one class of a module that compiles the native driver.
        setjmp_class = "tools.test_native_driver_hardening.TestRuntimeSetjmp"
        for path in ("src/rt/zz_new_unit.c", "src/rt/zz_new.h"):
            with self.subTest(path=path):
                self.assertIn(setjmp_class, contrib_check.python_test_modules([path]))
        for path in ("src/rt/sub/zz_new.c", "src/player/zz_new.c"):
            with self.subTest(path=path):
                self.assertNotIn(setjmp_class, contrib_check.python_test_modules([path]))
        # A class whose whole module is selected runs with it, not again on its own.
        both = contrib_check.python_test_modules(["src/rt/zz_new_unit.c", "tools/test_prereq_fetcher.py"])
        self.assertIn("tools.test_prereq_fetcher", both)
        self.assertNotIn("tools.test_prereq_fetcher.TestNetworkEgressAllowlist", both)

    def test_a_source_change_names_the_tree_readers_left_to_hosted_ci(self) -> None:
        """The review of #3706: the output named what it ran, not the tree readers it left to hosted CI."""
        everything = set(contrib_check.TREE_READER_HOSTED_ONLY)
        # Two are declared with what they list: every file below src/, and the Python tests of tests/native/.
        self.assertLessEqual({"tools.test_build_system_parity", "tools.test_ci_paths"}, everything)
        hosted = sorted(everything - {"tools.test_ci_paths"})
        self.assertEqual(contrib_check.hosted_tree_readers(["src/rt/zz_new.c"], []), hosted)
        self.assertEqual(contrib_check.hosted_tree_readers(["tests/native/zz_selftest.c"], []),
                         sorted(everything - {"tools.test_build_system_parity", "tools.test_ci_paths"}))
        self.assertEqual(contrib_check.hosted_tree_readers(["tests/native/test_zz_new.py"], []),
                         sorted(everything - {"tools.test_build_system_parity"}))
        self.assertEqual(contrib_check.hosted_tree_readers(["docs/zz.md", "tools/zz.py"], []), [])
        self.assertEqual(
            contrib_check.hosted_tree_readers(["src/rt/zz_new.c"], ["tools.test_nk_core"]),
            [module for module in hosted if module != "tools.test_nk_core"])
        gate = contrib_check.Gate("stub", contrib_check.PASS, "")
        out = io.StringIO()
        with contextlib.ExitStack() as stack:
            stack.enter_context(mock.patch.object(contrib_check, "changed_paths", return_value=["src/rt/zz_new.c"]))
            # What reads a changed file and is not run whole has a line of its own.
            stack.enter_context(mock.patch.object(
                contrib_check, "modules_left_to_hosted", return_value=["tools.test_production_smoke"]))
            for name in ("ruff_gate", "unit_gate", "c_gate", "markdown_gate", "docs_gate", "purity_gate"):
                stack.enter_context(mock.patch.object(contrib_check, name, return_value=gate))
            stack.enter_context(mock.patch.object(contrib_check, "publication_gate", return_value=[gate]))
            stack.enter_context(redirect_stdout(out))
            contrib_check.run("HEAD")
        self.assertIn("  tree readers left to hosted CI: " + ", ".join(hosted) + "\n", out.getvalue())
        self.assertIn("  modules that read a changed file, not run whole here: tools.test_production_smoke\n",
                      out.getvalue())

    @staticmethod
    def _fake_root(tmp: str, folders: tuple[str, ...], modules: dict[str, str]) -> Path:
        root = Path(tmp)
        for folder in folders:
            (root / folder).mkdir(parents=True, exist_ok=True)
        (root / "tools").mkdir(exist_ok=True)
        for name, text in modules.items():
            (root / "tools" / name).write_text(dedent(text), encoding="utf-8")
        return root

    def test_tree_readers_are_found_through_each_kind_of_folder_expression(self) -> None:
        walker = """\
            from pathlib import Path
            import unittest
            ROOT = Path(__file__).resolve().parent.parent
            RT = ROOT / "src" / "rt"
            FLAT = sorted(RT.glob("*.c"))
            DEEP = sorted((ROOT / "tests" / "native").rglob("*_selftest.c"))
            GONE = sorted((ROOT / "src" / "missing").glob("*"))
            RELATIVE = sorted(Path("scratch").glob("*"))
            JOINED = sorted(ROOT.joinpath("src", "core").glob("*.h"))
            CALLED = sorted(Path(ROOT, "src", "ui").glob("*.inc"))
            UNDER_ROOT = sorted(ROOT.glob("src/gen/*.c"))

            def computed(pattern):
                return sorted((ROOT / "src" / "player").glob(pattern))

            def looped(folders):
                for directory in (RT, ROOT / "src" / "core"):
                    yield from directory.rglob("*.h")
                for directory in folders:
                    yield from directory.glob("*.inl")

            COMPREHENDED = [path for directory in (RT, ROOT / "src" / "ui") for path in directory.rglob("*.S")]
            TRACKED = ["git", "ls-files", "-z", "--", "src/gen", "tests", "tools", "src/missing"]
            WHOLE = ["git", "ls-files"]

            class T(unittest.TestCase):
                def setUp(self):
                    self.audio = ROOT / "src" / "audio"

                def test_attribute(self):
                    self.assertTrue(list(self.audio.rglob("*.c")))
            """
        with tempfile.TemporaryDirectory() as tmp:
            root = self._fake_root(
                tmp, ("src/rt", "src/core", "src/ui", "src/gen", "src/player", "src/audio", "tests/native"),
                {"test_walker.py": walker})
            self.assertEqual(contrib_check.tree_reading_modules(root), {"tools.test_walker": frozenset({
                ("src/rt", "*.c", False),
                ("tests/native", "*_selftest.c", True),
                ("src/core", "*.h", False),       # joinpath (the ast.Call owner)
                ("src/ui", "*.inc", False),       # Path(ROOT, ...) (the ast.Call owner)
                ("src/gen", "*.c", False),        # the root with a constant pattern
                ("src/player", "*", False),       # a computed pattern matches every file
                ("src/audio", "*.c", True),       # self.audio (the ast.Attribute owner)
                ("src/rt", "*.h", True),          # a loop over a written list of folders (review of #3706)
                ("src/core", "*.h", True),        # ... each folder the loop name takes; not a parameter's
                ("src/rt", "*.S", True),          # the same loop in a comprehension
                ("src/ui", "*.S", True),
                ("src/gen", "*", True),           # a folder a written git ls-files names
                ("tests/native", "*", True),      # ... or that lies in one it names
            })})

    def test_a_tree_built_on_a_temporary_folder_is_not_the_checkout(self) -> None:
        """``tmp / "src" / "rt"`` is a copy the test makes, not the checkout's src/rt (review of
        #3706: tools.test_hst_doctor needed a hand-kept exclusion for this)."""
        copier = """\
            import tempfile
            from pathlib import Path
            ROOT = Path(__file__).resolve().parents[1]

            def copies():
                tmp = Path(tempfile.mkdtemp())
                gpu = tmp / "src" / "rt"
                return [*(tmp / "src" / "rt").glob("*.c"), *gpu.rglob("*"), *Path(tmp, "src", "rt").glob("*"),
                        *tmp.joinpath("src", "rt").glob("*"), *tmp.glob("src/rt/*.c")]

            def copied(root):
                return sorted((root / "tests" / "native").glob("*.c"))
            """
        reader = """\
            from pathlib import Path
            TOOLS = Path(__file__).resolve().parent
            ROOT = TOOLS.parent

            def listed(root: Path = ROOT):
                return sorted((root / "tests" / "native").glob("*.c"))
            """
        with tempfile.TemporaryDirectory() as tmp:
            root = self._fake_root(tmp, ("src/rt", "tests/native"),
                                   {"test_copier.py": copier, "test_reader.py": reader})
            self.assertEqual(contrib_check.tree_reading_modules(root), {
                "tools.test_reader": frozenset({("tests/native", "*.c", False)})})

    def test_a_tree_read_through_a_tools_helper_is_found(self) -> None:
        """tools/test_hle_sources.py reads src/rt/hle*.c through hle_sources.unlisted_hle_files();
        the review of #3706 added src/rt/hle_zz_r3706.c and the reader was not found."""
        helper = """\
            from pathlib import Path
            ROOT = Path(__file__).resolve().parents[1]

            def unlisted(root: Path = ROOT):
                return sorted((root / "src" / "rt").glob("hle*.c"))

            def wrapper():
                return unlisted()

            def unrelated():
                return 1
            """
        on_import = """\
            from pathlib import Path
            ROOT = Path(__file__).resolve().parents[1]
            SELFTESTS = sorted((ROOT / "tests" / "native").glob("*_selftest.c"))
            """
        hle = ("src/rt", "hle*.c", False)
        selftests = ("tests/native", "*_selftest.c", False)
        with tempfile.TemporaryDirectory() as tmp:
            root = self._fake_root(tmp, ("src/rt", "tests/native"), {
                "walk_helper.py": helper,
                "import_helper.py": on_import,
                "test_by_attribute.py": "import walk_helper\n\ndef t():\n    return walk_helper.wrapper()\n",
                "test_by_dotted.py": "import tools.walk_helper\n\nX = tools.walk_helper.unlisted()\n",
                "test_by_name.py": "from tools.walk_helper import unlisted as u\n\nX = u()\n",
                "test_by_import.py": "from tools import import_helper\n",
                "test_unrelated.py": "import walk_helper\n\nX = walk_helper.unrelated()\n",
            })
            self.assertEqual(contrib_check.tree_reading_modules(root), {
                "tools.test_by_attribute": frozenset({hle}),
                "tools.test_by_dotted": frozenset({hle}),
                "tools.test_by_name": frozenset({hle}),
                "tools.test_by_import": frozenset({selftests}),
            })

    def test_drift_names_an_unlisted_uncovered_stale_or_doubled_entry(self) -> None:
        walker = """\
            from pathlib import Path
            ROOT = Path(__file__).resolve().parent.parent
            FLAT = sorted((ROOT / "src" / "rt").glob("*.c"))
            DEEP = sorted((ROOT / "tests" / "native").rglob("*_selftest.c"))

            class T:
                pass
            """
        name = "tools.test_walker"
        with tempfile.TemporaryDirectory() as tmp:
            root = self._fake_root(tmp, ("src/rt", "tests/native"), {"test_walker.py": walker})

            def drift(table: Mapping[str, tuple[str, ...]], hosted_only: Mapping[str, str]) -> list[str]:
                problems: list[str] = contrib_check.tree_reader_drift(root, table, hosted_only)
                return problems

            covered: dict[str, tuple[str, ...]] = {"src/rt/*.c": (name,), "tests/native/": (name,)}
            self.assertEqual(drift(covered, {}), [])
            self.assertEqual(drift({}, {name: "slow; 9 s hosted"}), [])
            [unlisted] = drift({}, {})
            self.assertIn(f"{name} reads src/rt (glob '*.c'), tests/native (rglob '*_selftest.c')", unlisted)
            # A flat key misses the subfolders an rglob lists.
            self.assertEqual(
                drift({"src/rt/*.c": (name,), "tests/native/*_selftest.c": (name,)}, {}),
                [f"{name} lists tests/native/zz_sub/zz_drift_selftest.c (('tests/native', '*_selftest.c', True)); "
                 "no TREE_READER_TESTS key selects it there"])
            # A key for another module does not cover this one.
            self.assertIn(
                f"{name} lists src/rt/zz_drift.c (('src/rt', '*.c', False)); no TREE_READER_TESTS key selects it there",
                drift({"src/rt/": ("tools.test_other",), "tests/native/": (name,)}, {}))
            self.assertEqual(
                drift(covered, {name: "slow; 9 s hosted"}),
                [f"{name} is in both TREE_READER_TESTS and TREE_READER_HOSTED_ONLY"])
            # One class of a module left to hosted CI: the module must be on that list and define the class.
            slow = {name: "slow; 9 s hosted"}
            self.assertEqual(drift({"src/": (f"{name}.T",)}, slow), [])
            self.assertEqual(drift({"src/": (f"{name}.Nope",)}, slow),
                             [f"{name}.Nope: tools/test_walker.py defines no class Nope"])
            self.assertIn(f"{name}.T runs one class of {name}, which is not in TREE_READER_HOSTED_ONLY",
                          drift({"src/": (f"{name}.T",)}, {}))
            self.assertEqual(
                drift(covered, {"tools.test_gone": "slow; 9 s hosted"}),
                ["tools.test_gone is listed as a tree reader but no longer globs a src/ or tests/native/ folder"])

    def test_declared_scans_are_held_to_the_keys(self) -> None:
        """A folder that reaches a glob through a parameter the caller sets (tools/test_platform_seam.py's
        tree_sources(scopes=("src",))) is not in the source the walk reads; its declared scans are held
        to the keys like a found one, and a declaration whose module no longer globs is reported
        (second review of #3706)."""
        seam = """            from pathlib import Path
            ROOT = Path(__file__).resolve().parent.parent

            def tree_sources(root=ROOT, scopes=("src/player",)):
                return [p for scope in scopes for p in (root / scope).rglob("*")]

            X = tree_sources(scopes=("src",))
            """
        name = "tools.test_seam"
        declared = {"seam": {"root / scope": (("src", "*", True),)}}  # tree_sources() rglobs each scope its caller passes
        with tempfile.TemporaryDirectory() as tmp:
            root = self._fake_root(tmp, ("src/player",), {"test_seam.py": seam})
            (root / "src" / "player" / "a.c").write_text("", encoding="utf-8")
            self.assertEqual(contrib_check.tree_reading_modules(root), {})
            self.assertEqual(contrib_check.tree_reading_modules(root, declared), {name: frozenset({("src", "*", True)})})
            [unlisted] = contrib_check.tree_reader_drift(root, {}, {}, declared)
            self.assertIn(f"{name} reads src (rglob '*')", unlisted)
            self.assertIn(f"{name} lists src/zz_sub/zz_drift (('src', '*', True)); no TREE_READER_TESTS key selects it there",
                          contrib_check.tree_reader_drift(root, {"src/*": (name,)}, {}, declared))
            self.assertEqual(contrib_check.tree_reader_drift(root, {"src/": (name,)}, {}, declared), [])
            gone = {**declared, "gone": {"folder": ()}}
            self.assertEqual(contrib_check.tree_reader_drift(root, {"src/": (name,)}, {}, gone),
                             ["TREE_READER_DECLARED_SCANS says what 'folder' lists in tools/test_gone.py, which has "
                              "no such glob of an unclear folder"])


class TestClassLevelRouting(unittest.TestCase):
    """#3928: a module that names a changed source file only inside some test classes runs only
    those classes (and the classes that build on them); anything less certain runs it whole."""

    PREAMBLE = (
        "import unittest\n"
        "from pathlib import Path\n"
        "ROOT = Path(__file__).resolve().parent.parent\n"
    )

    def selection(self, modules: dict[str, str], changed: list[str], *,
                  reviews: dict[str, contrib_check.NarrowableModule] | None = None,
                  source_set_changed: bool = False,
                  tree_readers: dict[str, tuple[str, ...]] | None = None) -> dict[str, tuple[str, ...] | None]:
        """Route *changed* over the synthetic *modules*.  Unless *reviews* says otherwise, each
        module is listed as narrowable with every class droppable (and no run-time reads), and no
        tree reader is declared (*tree_readers*, ``TREE_READER_TESTS``)."""
        if reviews is None:
            reviews = {
                f"tools.{name}": contrib_check.NarrowableModule(keep={}, drop={
                    node.name: ((), "synthetic") for node in ast.parse(dedent(body)).body
                    if isinstance(node, ast.ClassDef)
                })
                for name, body in modules.items()
            }
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "src" / "rt").mkdir(parents=True)
            (root / "tests" / "native").mkdir(parents=True)
            (root / "tools").mkdir()
            for name in ("alpha.c", "beta.c", "gamma.h"):
                (root / "src" / "rt" / name).write_text("int x;\n", encoding="utf-8")
            (root / "tests" / "native" / "delta_selftest.c").write_text("int main(void) { return 0; }\n",
                                                                          encoding="utf-8")
            for name, body in modules.items():
                (root / "tools" / f"{name}.py").write_text(self.PREAMBLE + dedent(body), encoding="utf-8")
            with mock.patch.object(contrib_check, "ROOT", root), \
                    mock.patch.object(contrib_check, "NARROWABLE_MODULES", reviews), \
                    mock.patch.object(contrib_check, "TREE_READER_TESTS", tree_readers or {}):
                selection: dict[str, tuple[str, ...] | None] = contrib_check.python_test_selection(
                    changed, source_set_changed=source_set_changed)
                self.assertEqual(sorted(selection), contrib_check.python_test_modules(changed),
                                 "class-level routing must select exactly the modules module routing selects")
                return selection

    def test_only_the_class_that_reads_the_changed_file_runs(self) -> None:
        body = """
            class ReadsAlpha(unittest.TestCase):
                def test_it(self):
                    (ROOT / "src" / "rt" / "alpha.c").read_text()

            class ReadsBeta(unittest.TestCase):
                def test_it(self):
                    (ROOT / "src/rt/beta.c").read_text()

            class ReadsNothing(unittest.TestCase):
                def test_it(self):
                    pass
        """
        self.assertEqual(self.selection({"test_demo": body}, ["src/rt/alpha.c"]),
                         {"tools.test_demo": ("ReadsAlpha",)})
        self.assertEqual(self.selection({"test_demo": body}, ["src/rt/alpha.c", "src/rt/beta.c"]),
                         {"tools.test_demo": ("ReadsAlpha", "ReadsBeta")})

    def test_each_kind_of_source_change_keeps_its_readers(self) -> None:
        """A changed C source, header and native selftest each select every class that reads it."""
        body = """
            class Source(unittest.TestCase):
                PATH = "src/rt/alpha.c"

            class Header(unittest.TestCase):
                def test_it(self):
                    Path(ROOT, "src", "rt", "gamma.h")

            class Selftest(unittest.TestCase):
                HARNESS = '#include "delta_selftest.c"'

            class Unrelated(unittest.TestCase):
                pass
        """
        for changed, expected in (
            ("src/rt/alpha.c", ("Source",)),
            ("src/rt/gamma.h", ("Header",)),
            ("tests/native/delta_selftest.c", ("Selftest",)),
        ):
            with self.subTest(changed=changed):
                self.assertEqual(self.selection({"test_kinds": body}, [changed]), {"tools.test_kinds": expected})

    def test_subclasses_and_classes_that_name_a_selected_class_run_too(self) -> None:
        body = """
            class Base(unittest.TestCase):
                SOURCE = "src/rt/alpha.c"

            class Derived(Base):
                pass

            class DerivedAgain(Derived):
                pass

            class UsesHelper(unittest.TestCase):
                def test_it(self):
                    Base.SOURCE

            class Independent(unittest.TestCase):
                pass
        """
        self.assertEqual(self.selection({"test_tree": body}, ["src/rt/alpha.c"]),
                         {"tools.test_tree": ("Base", "Derived", "DerivedAgain", "UsesHelper")})

    def test_uncertain_modules_run_whole(self) -> None:
        cases = {
            "a reference at module scope": """
                SOURCE = ROOT / "src" / "rt" / "alpha.c"

                class A(unittest.TestCase):
                    ALSO = "src/rt/alpha.c"
            """,
            "a module-level helper naming the selected class": """
                class A(unittest.TestCase):
                    SOURCE = "src/rt/alpha.c"

                def load_tests(loader, tests, pattern):
                    return loader.loadTestsFromTestCase(A)
            """,
            "a mixin that is not a TestCase": """
                class Mixin:
                    SOURCE = "src/rt/alpha.c"

                class A(Mixin, unittest.TestCase):
                    pass
            """,
            "a base imported from elsewhere": """
                from somewhere import SharedTests

                class A(SharedTests):
                    SOURCE = "src/rt/alpha.c"
            """,
            "a deleted base class": """
                class A(unittest.TestCase):
                    SOURCE = "src/rt/alpha.c"

                del A
            """,
        }
        # Each case also has a class that names nothing, so a narrowed answer would leave it out.
        unrelated = """
            class Unrelated(unittest.TestCase):
                pass
        """
        for label, body in cases.items():
            with self.subTest(label):
                self.assertEqual(self.selection({"test_whole": dedent(body) + dedent(unrelated)}, ["src/rt/alpha.c"]),
                                 {"tools.test_whole": None})

    def test_a_module_selected_by_another_rule_runs_whole(self) -> None:
        body = """
            class A(unittest.TestCase):
                SOURCE = "src/rt/alpha.c"

            class B(unittest.TestCase):
                pass
        """
        self.assertEqual(self.selection({"test_own": body}, ["src/rt/alpha.c", "tools/test_own.py"]),
                         {"tools.test_own": None})

    def test_the_whole_module_switch(self) -> None:
        body = """
            class A(unittest.TestCase):
                SOURCE = "src/rt/alpha.c"

            class B(unittest.TestCase):
                pass
        """
        with mock.patch.dict(os.environ, {contrib_check.WHOLE_MODULES_ENV: "1"}):
            self.assertEqual(self.selection({"test_switch": body}, ["src/rt/alpha.c"]), {"tools.test_switch": None})

    TWO_CLASSES = """
        class A(unittest.TestCase):
            SOURCE = "src/rt/alpha.c"

        class B(unittest.TestCase):
            pass
    """

    def test_a_module_not_on_the_list_runs_whole(self) -> None:
        """#3930: narrowing is opt-in; a module with no review runs whole."""
        self.assertEqual(self.selection({"test_unlisted": self.TWO_CLASSES}, ["src/rt/alpha.c"], reviews={}),
                         {"tools.test_unlisted": None})

    def test_only_the_classes_a_review_drops_are_left_out(self) -> None:
        body = """
            class Reads(unittest.TestCase):
                SOURCE = "src/rt/alpha.c"

            class Kept(unittest.TestCase):
                pass

            class Unreviewed(unittest.TestCase):
                pass

            class Dropped(unittest.TestCase):
                pass
        """
        review = contrib_check.NarrowableModule(
            keep={"Kept": "lists src/ at run time"},
            drop={"Reads": ((), "names its file"), "Dropped": ((), "reads nothing at run time")},
        )
        self.assertEqual(self.selection({"test_review": body}, ["src/rt/alpha.c"],
                                        reviews={"tools.test_review": review}),
                         {"tools.test_review": ("Kept", "Reads", "Unreviewed")})
        everything = contrib_check.NarrowableModule(keep={"B": "lists src/"}, drop={"A": ((), "names its file")})
        self.assertEqual(self.selection({"test_all": self.TWO_CLASSES}, ["src/rt/alpha.c"],
                                        reviews={"tools.test_all": everything}),
                         {"tools.test_all": None}, "a selection of every class is the whole module")

    def test_a_dropped_class_that_gained_a_run_time_read_runs(self) -> None:
        """A class the review drops still runs once its run-time reads differ from the review's."""
        body = """
            import subprocess

            def _helper():
                return sorted((ROOT / "src").rglob("*.c"))

            class A(unittest.TestCase):
                SOURCE = "src/rt/alpha.c"

            class Lists(unittest.TestCase):
                def test_it(self):
                    _helper()

            class Starts(unittest.TestCase):
                def test_it(self):
                    subprocess.run(["make", "-n"])

            class Quiet(unittest.TestCase):
                pass
        """
        review = contrib_check.NarrowableModule(keep={}, drop={
            "A": ((), "names it"), "Lists": ((), "reviewed before the glob"),
            "Starts": (("process",), "a make probe"), "Quiet": ((), "reads nothing"),
        })
        self.assertEqual(self.selection({"test_drift": body}, ["src/rt/alpha.c"],
                                        reviews={"tools.test_drift": review}),
                         {"tools.test_drift": ("A", "Lists")})

    def test_a_class_that_starts_make_runs_when_a_source_the_make_parse_reads_changes(self) -> None:
        body = """
            import subprocess

            class Reads(unittest.TestCase):
                SOURCES = ("src/rt/alpha.c", "src/rt/gamma.h")

            class Starts(unittest.TestCase):
                def test_it(self):
                    subprocess.run(["make", "-n"])

            class Quiet(unittest.TestCase):
                pass
        """
        review = contrib_check.NarrowableModule(keep={}, drop={
            "Reads": ((), "names them"), "Starts": (("process",), "a make probe"), "Quiet": ((), "reads nothing"),
        })
        with mock.patch.object(contrib_check, "MAKE_PARSE_SOURCES", frozenset({"src/rt/gamma.h"})):
            for changed, expected in (("src/rt/alpha.c", ("Reads",)), ("src/rt/gamma.h", ("Reads", "Starts"))):
                with self.subTest(changed=changed):
                    self.assertEqual(self.selection({"test_parse": body}, [changed],
                                                    reviews={"tools.test_parse": review}),
                                     {"tools.test_parse": expected})

    def test_a_change_that_adds_or_removes_a_source_runs_every_module_whole(self) -> None:
        self.assertEqual(self.selection({"test_set": self.TWO_CLASSES}, ["src/rt/alpha.c"]),
                         {"tools.test_set": ("A",)})
        self.assertEqual(self.selection({"test_set": self.TWO_CLASSES}, ["src/rt/alpha.c"], source_set_changed=True),
                         {"tools.test_set": None})

    def test_source_set_changes_names_added_and_removed_sources(self) -> None:
        """Committed and uncommitted additions and removals count; an edit and a file outside the
        source trees do not."""
        env = {**os.environ, "GIT_AUTHOR_NAME": "Nakagawa Recomp Tests", "GIT_AUTHOR_EMAIL": "tests@invalid",
               "GIT_COMMITTER_NAME": "Nakagawa Recomp Tests", "GIT_COMMITTER_EMAIL": "tests@invalid",
               "GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_NOSYSTEM": "1"}
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            root = Path(tmp)

            def git(*args: str) -> None:
                subprocess.run(["git", *args], cwd=root, env=env, check=True, capture_output=True)

            def write(path: str, text: str = "int x;\n") -> None:
                (root / path).parent.mkdir(parents=True, exist_ok=True)
                (root / path).write_text(text, encoding="utf-8")

            git("init", "-q", "-b", "base")
            for path in ("src/rt/kept.c", "src/rt/gone.c", "tests/native/moved_selftest.c", "docs/a.md"):
                write(path)
            git("add", "-A")
            git("commit", "-q", "-m", "base")
            git("checkout", "-q", "-b", "topic")
            write("src/rt/kept.c", "int y;\n")
            write("docs/b.md")
            git("add", "-A")
            git("commit", "-q", "-m", "edit only")
            with mock.patch.dict(os.environ, env), mock.patch.object(contrib_check, "ROOT", root):
                self.assertEqual(contrib_check.source_set_changes("base"), [])
                git("rm", "-q", "src/rt/gone.c")
                git("commit", "-q", "-m", "remove")
                git("mv", "tests/native/moved_selftest.c", "tests/native/renamed_selftest.c")
                write("src/rt/untracked.c")
                self.assertEqual(contrib_check.source_set_changes("base"), [
                    "src/rt/gone.c", "src/rt/untracked.c",
                    "tests/native/moved_selftest.c", "tests/native/renamed_selftest.c",
                ])

    def test_a_tree_reader_is_never_narrowed(self) -> None:
        """A module (or one of its classes) selected because it scans a tree (TREE_READER_TESTS)
        runs whole, even when it is listed as narrowable and names the changed file (#3706)."""
        self.assertEqual(self.selection({"test_scan": self.TWO_CLASSES}, ["src/rt/alpha.c"]),
                         {"tools.test_scan": ("A",)})
        for entry in ("tools.test_scan", "tools.test_scan.B"):
            with self.subTest(entry=entry):
                self.assertEqual(self.selection({"test_scan": self.TWO_CLASSES}, ["src/rt/alpha.c"],
                                                tree_readers={"src/rt/": (entry,)}),
                                 {"tools.test_scan": None})

    def test_real_tree_readers_run_whole(self) -> None:
        """In the repository: every module ``TREE_READER_TESTS`` selects runs whole."""
        for key, entries in contrib_check.TREE_READER_TESTS.items():
            example = key + "x.c" if key.endswith("/") else key.replace("*", "x")
            selection = contrib_check.python_test_selection([example])
            for entry in entries:
                with self.subTest(key=key, entry=entry):
                    module = entry if entry.count(".") == 1 else entry.rpartition(".")[0]
                    runs = selection.get(module, "absent") is None or (module not in selection and entry in selection)
                    self.assertTrue(runs, f"{entry} is not run whole for {example}: {selection.get(module)}")

    def test_a_module_with_load_tests_runs_whole(self) -> None:
        body = self.TWO_CLASSES + """
        def load_tests(loader, tests, pattern):
            return tests
        """
        self.assertEqual(self.selection({"test_loader": body}, ["src/rt/alpha.c"]), {"tools.test_loader": None})

    def test_a_licence_text_change_runs_the_notices_module_whole(self) -> None:
        """#3930 review: a byte appended to a recorded licence text narrowed the notices module to
        a class that reads no licence text, leaving out the class that checks its digest."""
        licence = "src/rt/atrac3p/LICENSE.LGPLv2.1.txt"
        self.assertTrue((ROOT / licence).is_file())
        selection = contrib_check.python_test_selection([licence])
        self.assertIn("tools.test_third_party_notices", selection)
        self.assertIsNone(selection["tools.test_third_party_notices"])

    def test_real_modules_keep_every_class_that_reads_a_runtime_file(self) -> None:
        """In the repository: a one-file runtime change narrows the slow build-truth module to the
        classes that read the file, and never drops one of them."""
        for changed in ("src/rt/ge.c", "src/rt/recomp.c", "src/rt/sched.c", "src/rt/recomp.h",
                        "tests/native/dispatch_isolation_selftest.c"):
            with self.subTest(changed=changed):
                selection = contrib_check.python_test_selection([changed])
                self.assertEqual(sorted(selection), contrib_check.python_test_modules([changed]))
                for module, classes in selection.items():
                    if classes is None:
                        continue
                    self.assertIn(module, contrib_check.NARROWABLE_MODULES, f"{module} is narrowed but not listed")
                    self.assertLessEqual(set(contrib_check.NARROWABLE_MODULES[module].keep), set(classes))
                    path = ROOT / (module.replace(".", "/") + ".py")
                    text = path.read_text(encoding="utf-8")
                    scopes = contrib_check._module_source_scopes(ROOT, path, text)
                    readers = {scope for scope, found in scopes.items() if changed in found}
                    self.assertNotIn(contrib_check.MODULE_SCOPE, readers)
                    self.assertLessEqual(readers, set(classes), f"{module} dropped a class that reads {changed}")
        ge = contrib_check.python_test_selection(["src/rt/ge.c"])
        self.assertIn("StrbufSafetyTests", ge["tools.test_build_truth"] or ())
        self.assertNotIn("BuildArtifactLifecycleTests", ge["tools.test_build_truth"] or ("BuildArtifactLifecycleTests",))
        header = contrib_check.python_test_selection(["src/rt/recomp.h"])["tools.test_build_truth"] or ()
        self.assertIn("BuildArtifactLifecycleTests", header or ("BuildArtifactLifecycleTests",),
                      "a class that starts make must run when a file the make parse reads changes")

    def test_the_unit_gate_runs_only_the_named_classes(self) -> None:
        source = dedent("""
            import unittest


            class Passes(unittest.TestCase):
                def test_pass(self):
                    pass


            class Fails(unittest.TestCase):
                def test_fail(self):
                    self.fail("NARROWED_FAILURE")
        """)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            root = Path(directory)
            (root / "tools").mkdir()
            (root / "tools" / "__init__.py").touch()
            (root / "tools" / "test_narrowed.py").write_text(source, encoding="utf-8")
            with (
                mock.patch.object(contrib_check, "ROOT", root),
                mock.patch.object(contrib_check, "GATE_PYTHON", sys.executable),
                redirect_stdout(io.StringIO()) as output,
            ):
                passing = contrib_check.unit_gate(["tools.test_narrowed"], classes={"tools.test_narrowed": ("Passes",)})
                failing = contrib_check.unit_gate(["tools.test_narrowed"], classes={"tools.test_narrowed": ("Fails",)})
                whole = contrib_check.unit_gate(["tools.test_narrowed"])
        self.assertEqual(passing.status, contrib_check.PASS, output.getvalue())
        self.assertEqual(failing.status, contrib_check.FAIL)
        self.assertIn("FAIL: tools.test_narrowed.Fails.test_fail", failing.detail)
        self.assertEqual(whole.status, contrib_check.FAIL)
        # A narrowed run never reads as the whole module's result, in its own line or the summary.
        self.assertIn("tools.test_narrowed NARROWED to 1 class(es), not the whole module (Passes) PASS",
                      output.getvalue())
        self.assertIn("only some classes (tools.test_narrowed); hosted CI runs every module whole", passing.detail)
        self.assertIn("only some classes (tools.test_narrowed)", failing.detail)
        self.assertNotIn("only some classes", whole.detail)


class TestDocumentClassRouting(unittest.TestCase):
    """#3928: a module selected only for naming a changed prose document runs the classes whose
    code names it and every class its review does not let a document change drop; anything less
    certain runs it whole.  Each row is a changed-path set and the exact selection."""

    BODY = """
        import subprocess

        class ReadsReadme(unittest.TestCase):
            def test_it(self):
                (ROOT / "README.md").read_text()

        class ReadsSetup(unittest.TestCase):
            PAGE = "docs/SETUP.md"

        class Builds(unittest.TestCase):
            def test_it(self):
                # Mentions AGENTS.md and README.md in a comment only.
                subprocess.run(["make", "player"])

        class Light(unittest.TestCase):
            pass

        class UsesBuilds(unittest.TestCase):
            def test_it(self):
                Builds("test_it")
    """

    REVIEW = contrib_check.NarrowableModule(
        keep={"Light": "always", "UsesBuilds": "always", "ReadsReadme": "x", "ReadsSetup": "x", "Builds": "x"},
        drop={},
        document_drop={
            "ReadsReadme": ((), "reads README.md by name"),
            "ReadsSetup": ((), "names docs/SETUP.md"),
            "Builds": (("process",), "its build reads no prose document"),
        },
    )

    def route(self, changed: list[str], *, body: str | None = None,
              review: contrib_check.NarrowableModule | None = REVIEW, source_set_changed: bool = False,
              env: dict[str, str] | None = None) -> dict[str, tuple[str, ...] | None]:
        reviews = {} if review is None else {"tools.test_docs": review}
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "src" / "rt").mkdir(parents=True)
            (root / "src" / "rt" / "alpha.c").write_text("int x;\n", encoding="utf-8")
            (root / "tools").mkdir()
            (root / "tools" / "test_docs.py").write_text(
                TestClassLevelRouting.PREAMBLE + dedent(self.BODY if body is None else body), encoding="utf-8")
            clean = {key: value for key, value in os.environ.items() if key != contrib_check.WHOLE_MODULES_ENV}
            with mock.patch.dict(os.environ, {**clean, **(env or {})}, clear=True), \
                    mock.patch.object(contrib_check, "ROOT", root), \
                    mock.patch.object(contrib_check, "NARROWABLE_MODULES", reviews), \
                    mock.patch.object(contrib_check, "TREE_READER_TESTS", {}):
                selection: dict[str, tuple[str, ...] | None] = contrib_check.python_test_selection(
                    changed, source_set_changed=source_set_changed)
                self.assertEqual(sorted(selection), contrib_check.python_test_modules(changed),
                                 "class-level routing must select exactly the modules module routing selects")
                return selection

    def test_the_routing_table(self) -> None:
        light = ("Light", "UsesBuilds")
        table: list[tuple[list[str], tuple[str, ...] | None]] = [
            # A prose page a class names: that class and every class the review keeps.
            (["README.md"], ("Light", "ReadsReadme", "UsesBuilds")),
            (["docs/SETUP.md"], ("Light", "ReadsSetup", "UsesBuilds")),
            (["README.md", "docs/SETUP.md"], ("Light", "ReadsReadme", "ReadsSetup", "UsesBuilds")),
            # Named only in a comment: no class reads it by name, so only the kept classes run.
            (["AGENTS.md"], light),
            # The same file name outside the prose set (an asset's README, a deeper docs folder).
            (["assets/README.md"], None),
            (["docs/cleanroom/README.md"], None),
            (["README.md", "assets/README.md"], None),
            # Anything a dropped class could read beside the page: the Makefile, mk/, a tool or
            # helper, the test module itself, the router, a fixture.
            (["README.md", "Makefile"], None),
            (["README.md", "mk/pipeline.mk"], None),
            (["README.md", "tools/scratch_dir.py"], None),
            (["README.md", "tools/test_docs.py"], None),
            (["README.md", "tools/contrib_check.py"], None),
            (["README.md", "tests/fixtures/x/README.md"], None),
            # A source no class names beside the page: Builds may compile it, and the source review
            # does not let a source change drop Builds, so the page cannot drop it either.
            (["README.md", "src/rt/alpha.c"], None),
            (["AGENTS.md", "src/rt/alpha.c"], None),
        ]
        for changed, expected in table:
            with self.subTest(changed=changed):
                self.assertEqual(self.route(changed).get("tools.test_docs", "absent"), expected)
        # Only a class both reviews drop stays out: with a source review that drops Builds the page
        # beside the source leaves Builds out again, while ReadsSetup, which only the document
        # review drops, now runs.
        source_reviewed = dataclasses.replace(self.REVIEW, drop={"Builds": (("process",), "compiles nothing")})
        self.assertEqual(self.route(["README.md", "src/rt/alpha.c"], review=source_reviewed)["tools.test_docs"],
                         ("Light", "ReadsReadme", "ReadsSetup", "UsesBuilds"))

    def test_the_document_rule_alone_never_narrows_for_a_page_outside_the_prose_set(self) -> None:
        """``_document_test_classes`` holds its own line: ``narrowing_blockers`` also stops these
        changes, and neither check may lean on the other."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools").mkdir()
            (root / "tools" / "test_docs.py").write_text(
                TestClassLevelRouting.PREAMBLE + dedent(self.BODY), encoding="utf-8")
            with mock.patch.object(contrib_check, "NARROWABLE_MODULES", {"tools.test_docs": self.REVIEW}):
                for changed, expected in (
                    (["README.md"], ("Light", "ReadsReadme", "UsesBuilds")),
                    (["assets/README.md"], None),
                    (["README.md", "docs/cleanroom/README.md"], None),
                ):
                    with self.subTest(changed=changed):
                        self.assertEqual(contrib_check._document_test_classes(changed, root),
                                         {"tools.test_docs": expected})

    def test_uncertain_document_routes_run_whole(self) -> None:
        cases = {
            "not on the list": dict(review=None),
            "a review with no document_drop": dict(
                review=contrib_check.NarrowableModule(keep={"Light": "x"}, drop={"Builds": (("process",), "x")})),
            "the whole-module switch": dict(env={contrib_check.WHOLE_MODULES_ENV: "1"}),
            "a source added or removed": dict(source_set_changed=True),
            "a module-scope literal names it": dict(body=dedent(self.BODY) + '\nPAGE = "README.md"\n'),
            "load_tests": dict(body=dedent(self.BODY) + "\ndef load_tests(loader, tests, pattern):\n    return tests\n"),
        }
        for label, options in cases.items():
            with self.subTest(label):
                self.assertIsNone(self.route(["README.md"], **options)["tools.test_docs"])

    def test_a_dropped_class_whose_reads_changed_runs(self) -> None:
        review = contrib_check.NarrowableModule(
            keep={}, drop={},
            document_drop={**self.REVIEW.document_drop, "Builds": ((), "reviewed before it started make")})
        self.assertEqual(self.route(["AGENTS.md"], review=review)["tools.test_docs"],
                         ("Builds", "Light", "UsesBuilds"))

    def test_a_class_that_names_a_dropped_reader_runs_with_it(self) -> None:
        body = self.BODY + """
        class ChecksReadme(ReadsReadme):
            pass
        """
        review = contrib_check.NarrowableModule(
            keep={}, drop={}, document_drop={**self.REVIEW.document_drop, "ChecksReadme": ((), "x")})
        self.assertEqual(self.route(["README.md"], body=body, review=review)["tools.test_docs"],
                         ("ChecksReadme", "Light", "ReadsReadme", "UsesBuilds"))

    def test_a_source_and_a_document_change_run_the_classes_either_needs(self) -> None:
        body = self.BODY + """
        class ReadsAlpha(unittest.TestCase):
            SOURCE = "src/rt/alpha.c"
        """
        review = contrib_check.NarrowableModule(
            keep={"Light": "x", "UsesBuilds": "x", "Builds": "x", "ReadsReadme": "x", "ReadsSetup": "x"},
            drop={"ReadsAlpha": ((), "names its file"), "ReadsReadme": ((), "x"), "ReadsSetup": ((), "x")},
            document_drop={**self.REVIEW.document_drop, "ReadsAlpha": ((), "x")})
        self.assertEqual(self.route(["src/rt/alpha.c"], body=body, review=review)["tools.test_docs"],
                         ("Builds", "Light", "ReadsAlpha", "UsesBuilds"))
        self.assertEqual(self.route(["README.md"], body=body, review=review)["tools.test_docs"],
                         ("Light", "ReadsReadme", "UsesBuilds"))
        self.assertEqual(self.route(["src/rt/alpha.c", "README.md"], body=body, review=review)["tools.test_docs"],
                         ("Builds", "Light", "ReadsAlpha", "ReadsReadme", "UsesBuilds"))

    def test_a_source_change_beside_a_build_input_runs_whole(self) -> None:
        """The #3930 source narrowing had the same gap: a dropped class that starts make was left
        out of a change to the Makefile or to a helper it imports when a source changed too."""
        for extra in ("Makefile", "mk/pipeline.mk", "tools/makefile_text.py", "tools/title_codegen_plan.py"):
            with self.subTest(extra=extra):
                selection = contrib_check.python_test_selection(["src/rt/ge.c", extra])
                self.assertIsNone(selection["tools.test_build_truth"])
        self.assertIsNotNone(contrib_check.python_test_selection(["src/rt/ge.c"])["tools.test_build_truth"])

    def test_prose_documents(self) -> None:
        # Spelled through the constant and synthetic names: a document named in this module selects
        # it for every change to that document (_doc_reader_tests_for_paths).
        for path in (*sorted(contrib_check.PROSE_ROOT_DOCUMENTS), "docs/SETUP.md", "docs/README.md",
                     "docs/ANY_PAGE.md"):
            with self.subTest(path=path):
                self.assertTrue(contrib_check.is_prose_document(path))
        for path in ("docs/cleanroom/ANY_SPEC.md", "docs/decisions/README.md", "assets/README.md",
                     "ANY_NOTICE.md", "third_party/stb/PROVENANCE.md", "docs/images/a.png",
                     "docs/x.txt", "src/rt/README.md", "Makefile"):
            with self.subTest(path=path):
                self.assertFalse(contrib_check.is_prose_document(path))

    def test_real_document_changes(self) -> None:
        """In the repository: a prose page leaves the package-route build out, keeps every class
        that names the page, and never narrows for a page outside the prose set."""
        route = "tools.test_player_package_route"
        path = ROOT / "tools" / "test_player_package_route.py"
        text = path.read_text(encoding="utf-8")
        # The release pages the route module itself reads, found in its text, so this module names
        # no page of its own (a page named here would select this module for every edit to it).
        pages = sorted(set(re.findall(r'ROOT / "docs" / "(\w+\.md)"', text)))
        self.assertGreaterEqual(len(pages), 2, "the route module no longer reads release pages by name")
        for changed in (*(f"docs/{page}" for page in pages), "README.md", "AGENTS.md"):
            with self.subTest(changed=changed):
                selection = contrib_check.python_test_selection([changed])
                self.assertEqual(sorted(selection), contrib_check.python_test_modules([changed]))
                classes = selection[route]
                self.assertIsNotNone(classes)
                self.assertNotIn("TestPlayerPackageRoute", classes)
                scopes = contrib_check._module_document_scopes(path, text, frozenset({PurePosixPath(changed).name}))
                readers = {scope for scope, found in scopes.items() if found}
                self.assertNotIn(contrib_check.MODULE_SCOPE, readers)
                self.assertLessEqual(readers, set(classes), f"a class that names {changed} was dropped")
                for module, narrowed in selection.items():
                    if narrowed is not None:
                        self.assertIn(module, contrib_check.NARROWABLE_MODULES)
        self.assertIn("TestReleaseDocumentation", contrib_check.python_test_selection(["README.md"])[route])
        for changed in ("assets/README.md", "third_party/stb/PROVENANCE.md", "src/player/ui/scr_library.c",
                        "tools/test_player_package_route.py"):
            with self.subTest(changed=changed):
                self.assertIsNone(contrib_check.python_test_selection([changed])[route])
        agents = contrib_check.python_test_selection(["AGENTS.md"])["tools.test_build_truth"]
        self.assertIsNotNone(agents)
        self.assertNotIn("BuildArtifactLifecycleTests", agents)
        self.assertIn("MachinePortabilityTests", agents, "a class that reads every tracked file always runs")

    def test_comment_only_pages_skip_only_reviewed_classes(self) -> None:
        """#4174: keep the modules, but not the builds selected by a comment alone."""
        smoke = "tools.test_production_smoke"
        hle = "tools.test_hle_manifest"
        # Avoid making this module a reader of an additional real document.
        oracle = "docs/" + "_".join(("HARDWARE", "ORACLE.md"))
        for page, module, kept, skipped in (
            ("docs/SETUP.md", smoke, "TestProductStatusCopy", "TestSanitizedBringup"),
            ("AGENTS.md", hle, "LiveEvidenceChainTests", "LiveManifestTests"),
        ):
            with self.subTest(page=page):
                selection = contrib_check.python_test_selection([page])
                self.assertEqual(sorted(selection), contrib_check.python_test_modules([page]))
                classes = selection[module]
                self.assertIsNotNone(classes)
                self.assertIn(kept, classes)
                self.assertNotIn(skipped, classes)
                if module == smoke:
                    self.assertNotIn("TestProductionSmokePackage", classes)
                    self.assertNotIn("TestCodegenStageReuse", classes)
                    self.assertNotIn("TestBringupCaptureRounds", classes)
                else:
                    self.assertIn("EvidenceTierTests", classes)
                    self.assertIn("ProfileZeroImportGateTests", classes)
                    self.assertIn("LiveTriageTests", classes)
                    self.assertNotIn("CensusTests", classes)
                # The second page need not be named by this module. A planner or manifest
                # helper can still read it. A source may also be compiled indirectly.
                for extra in (oracle, "docs/OTHER.md", "src/rt/ge.c"):
                    self.assertIsNone(contrib_check.python_test_selection([page, extra])[module], extra)
                with mock.patch.dict(os.environ, {contrib_check.WHOLE_MODULES_ENV: "1"}):
                    self.assertIsNone(contrib_check.python_test_selection([page])[module])
        self.assertIsNone(contrib_check.python_test_selection([oracle])[hle])

    def test_a_page_beside_a_source_never_drops_a_class_the_source_needs(self) -> None:
        """Review finding on #4170: README.md with a player source left the package-route build
        out, though the build compiles that source; the base ran the whole module for both."""
        for source in ("src/player/player_state.c", "src/player/main.c"):
            with self.subTest(source=source):
                self.assertTrue((ROOT / source).is_file(), source)
                classes = contrib_check.python_test_selection(["README.md", source])[
                    "tools.test_player_package_route"]
                if classes is not None:
                    self.assertIn("TestPlayerPackageRoute", classes)
        # A class the source review lets that change drop still stays out beside a page.
        both = contrib_check.python_test_selection(["AGENTS.md", "src/rt/ge.c"])["tools.test_build_truth"]
        self.assertIsNotNone(both)
        self.assertNotIn("BuildArtifactLifecycleTests", both)

    def test_every_source_folder_beside_every_prose_page(self) -> None:
        """A page never widens what a source change may leave out: for one file in each folder
        under SOURCE_TEST_ROOTS beside each kind of prose page, every class a narrowed module
        leaves out is one the source review lets that file's change drop."""
        firsts: dict[Path, Path] = {}
        for top in contrib_check.SOURCE_TEST_ROOTS:
            for path in sorted((ROOT / top).rglob("*")):
                if path.is_file():
                    firsts.setdefault(path.parent, path)
        self.assertGreater(len(firsts), 10)
        route = (ROOT / "tools" / "test_player_package_route.py").read_text(encoding="utf-8")
        docs_page = "docs/" + sorted(set(re.findall(r'ROOT / "docs" / "(\w+\.md)"', route)))[0]
        pages = (*sorted(contrib_check.PROSE_ROOT_DOCUMENTS), docs_page)
        for source in sorted(path.relative_to(ROOT).as_posix() for path in firsts.values()):
            for page in pages:
                for module, classes in contrib_check.python_test_selection([page, source]).items():
                    if classes is None or module.count(".") != 1:
                        continue
                    module_path = ROOT / "tools" / f"{module.rpartition('.')[2]}.py"
                    text = module_path.read_text(encoding="utf-8")
                    tree = ast.parse(text)
                    every = {node.name for node in tree.body if isinstance(node, ast.ClassDef)}
                    allowed = contrib_check._droppable_classes(module, module_path, text, {source})
                    with self.subTest(page=page, source=source, module=module):
                        self.assertLessEqual(every - set(classes), allowed)


def _json_strings(value: object) -> Iterator[str]:
    """Every string anywhere in a parsed JSON document."""
    if isinstance(value, str):
        yield value
    elif isinstance(value, dict):
        for item in value.values():
            yield from _json_strings(item)
    elif isinstance(value, list):
        for item in value:
            yield from _json_strings(item)


class TestNarrowableModuleReviews(unittest.TestCase):
    """#3930: the review behind each module on the narrowing list stays true.

    It fails when a listed module gains or loses a test class (so every new class is reviewed
    before narrowing can leave it out) and when a class the review drops reaches a run-time read
    the review did not record (a listing, a started process, a parsed data file, or a call into
    another project module).  Its limits are ``_run_time_reads``'s: it does not see what a
    started process or an imported module reads, a call through a name bound at run time, or an
    import inside a function; the recorded reason for each dropped class covers those."""

    def test_every_class_of_a_listed_module_is_reviewed(self) -> None:
        for module, review in contrib_check.NARROWABLE_MODULES.items():
            with self.subTest(module=module):
                text = (ROOT / (module.replace(".", "/") + ".py")).read_text(encoding="utf-8")
                classes = {node.name for node in ast.parse(text).body if isinstance(node, ast.ClassDef)}
                self.assertFalse(set(review.keep) & set(review.drop), "a class is both kept and dropped")
                self.assertEqual(set(review.keep) | set(review.drop), classes,
                                 f"{module}: review each new class (NARROWABLE_MODULES) and drop removed ones")
                for name, why in (*review.keep.items(), *((n, w) for n, (_r, w) in review.drop.items())):
                    self.assertTrue(why.strip(), f"{module}.{name} has no recorded reason")
                for name, (_reads, why) in (review.document_drop or {}).items():
                    self.assertIn(name, classes, f"{module}: document_drop names a class the module lacks")
                    self.assertTrue(why.strip(), f"{module}.{name} has no recorded reason for documents")

    def test_a_dropped_class_reads_only_what_its_review_recorded(self) -> None:
        for module, review in contrib_check.NARROWABLE_MODULES.items():
            path = ROOT / (module.replace(".", "/") + ".py")
            reads = contrib_check._module_run_time_reads(path, path.read_text(encoding="utf-8"))
            for name, (recorded, _why) in (*review.drop.items(), *(review.document_drop or {}).items()):
                with self.subTest(module=module, cls=name):
                    self.assertEqual(reads.get(name), frozenset(recorded),
                                     f"{module}.{name}: its run-time reads changed; review it again "
                                     "or move it to keep")

    def test_no_build_or_package_input_is_a_prose_document(self) -> None:
        """The ``document_drop`` reviews rest on this: no Makefile line other than an error, warning
        or info message names a prose document, and neither does a package notice or a third-party
        file the component inventory lists (``tools/package_notices.py`` stages those)."""
        named: list[str] = []
        for makefile in (ROOT / "Makefile", *sorted((ROOT / "mk").glob("*.mk"))):
            for line in makefile.read_text(encoding="utf-8").splitlines():
                if line.lstrip().startswith("#") or re.search(r"\$\((?:error|warning|info) ", line):
                    continue
                named += [token for token in re.findall(r"[\w./-]+\.md\b", line)
                          if contrib_check.is_prose_document(token)]
        self.assertEqual(named, [], "a make input is a prose document; review document_drop again")
        import package_notices
        inventory = json.loads((ROOT / package_notices.COMPONENTS_IDENTITY).read_text(encoding="utf-8"))
        files = [value for value in _json_strings(inventory) if value.endswith(".md")]
        self.assertTrue(files or inventory, "the component inventory could not be read")
        for path in (*package_notices.PROJECT_NOTICE_FILES, *files):
            with self.subTest(path=path):
                self.assertFalse(contrib_check.is_prose_document(path), f"{path} is staged into packages")

    def test_the_make_parse_reads_only_the_recorded_sources(self) -> None:
        """Every ``src/`` or ``tests/native/`` file a parse-time ``$(shell ...)`` or ``$(file <...)``
        names, directly or through a ``VAR := path`` assignment, is in ``MAKE_PARSE_SOURCES``.
        It does not see a file a tool started at parse time opens without being given it."""
        text = read_makefile(ROOT)
        assigned = {
            match.group(1): match.group(2)
            for match in re.finditer(r"^([A-Za-z_][A-Za-z0-9_]*)\s*:?=\s*((?:src|tests/native)/\S+)\s*$", text, re.M)
        }
        named: set[str] = set()
        for line in text.splitlines():
            if "$(shell" not in line and "$(file <" not in line:
                continue
            named.update(re.findall(r"(?<![\w/.-])((?:src|tests/native)/[\w./-]*\w)", line))
            named.update(assigned[var] for var in re.findall(r"\$\(([A-Za-z_][A-Za-z0-9_]*)\)", line) if var in assigned)
        self.assertEqual(named, set(contrib_check.MAKE_PARSE_SOURCES))

    def test_the_reads_detector_sees_each_kind_of_run_time_read(self) -> None:
        source = dedent("""
            import glob, json, os, subprocess, unittest
            from subprocess import check_output as run_it
            import makefile_text
            from build_profile import load as load_profile

            LISTED = sorted(glob.glob("src/*.c"))

            def _walk():
                return list(os.walk("tests/native"))

            def _deeper():
                return _walk()

            class Plain(unittest.TestCase):
                def test_it(self):
                    Path("src/rt/ge.c").read_text()

            class Globs(unittest.TestCase):
                def test_it(self):
                    ROOT.rglob("*.c")

            class ListsFiles(unittest.TestCase):
                def test_it(self):
                    self.git("ls-files", "-z")

            class UsesAConstant(unittest.TestCase):
                FILES = LISTED

            class Helper(unittest.TestCase):
                def test_it(self):
                    _deeper()

            class Starts(unittest.TestCase):
                def test_it(self):
                    subprocess.run(["make"])

            class StartsByName(unittest.TestCase):
                def test_it(self):
                    run_it(["make"])

            class Parses(unittest.TestCase):
                def test_it(self):
                    json.loads("{}")

            class Imports(unittest.TestCase):
                def test_it(self):
                    makefile_text.read_makefile()
                    load_profile()

            class Inherits(Globs):
                pass
        """)
        with tempfile.TemporaryDirectory() as tmp:
            tools = Path(tmp)
            for name in ("makefile_text", "build_profile", "test_detect"):
                (tools / f"{name}.py").write_text("", encoding="utf-8")
            reads = contrib_check._module_run_time_reads(tools / "test_detect.py", source)
        self.assertEqual(reads, {
            "Plain": frozenset(),
            "Globs": frozenset({"enumerate"}),
            "ListsFiles": frozenset({"enumerate"}),
            "UsesAConstant": frozenset({"enumerate"}),
            "Helper": frozenset({"enumerate"}),
            "Starts": frozenset({"process"}),
            "StartsByName": frozenset({"process"}),
            "Parses": frozenset({"parse"}),
            "Imports": frozenset({"imported:makefile_text", "imported:build_profile"}),
            "Inherits": frozenset({"enumerate"}),
        })


class TestOtherGatesOverlapThePythonStep(unittest.TestCase):
    """#3928: the gates that do not depend on the test modules run while they run, but never
    alongside a module that edits tracked files."""

    def run_with(self, modules: list[str], *, overlap: bool) -> str:
        gate = contrib_check.Gate("x", contrib_check.PASS)
        events: list[str] = []
        # Both gates must start before either finishes. The timeout only bounds a broken test.
        started = threading.Barrier(2, timeout=10) if overlap else None

        def slow_unit(selected: list[str], classes: object = None) -> contrib_check.Gate:
            events.append("unit-start")
            if started:
                started.wait()
            events.append("unit-end")
            return contrib_check.Gate("python-unittest", contrib_check.PASS)

        def slow_publication() -> tuple[contrib_check.Gate, contrib_check.Gate]:
            events.append("publication-start")
            if started:
                started.wait()
            events.append("publication-end")
            return contrib_check.Gate("publication-policy", contrib_check.PASS), \
                contrib_check.Gate("publication-safety", contrib_check.PASS)

        selection = {module: None for module in modules}
        output = io.StringIO()
        with mock.patch.object(contrib_check, "changed_paths", return_value=["tools/demo.py"]), \
                mock.patch.object(contrib_check, "python_test_selection", return_value=selection), \
                mock.patch.object(contrib_check, "untested_changes", return_value=[]), \
                mock.patch.object(contrib_check, "ruff_gate", return_value=gate), \
                mock.patch.object(contrib_check, "unit_gate", side_effect=slow_unit), \
                mock.patch.object(contrib_check, "c_gate", return_value=gate), \
                mock.patch.object(contrib_check, "markdown_gate", return_value=gate), \
                mock.patch.object(contrib_check, "docs_gate", return_value=gate), \
                mock.patch.object(contrib_check, "purity_gate", return_value=gate), \
                mock.patch.object(contrib_check, "publication_gate", side_effect=slow_publication), \
                redirect_stdout(output):
            gates = contrib_check.run("origin/main")
        self.assertEqual([g.name for g in gates][1], "python-unittest")
        self.assertEqual([g.name for g in gates][-2:], ["publication-policy", "publication-safety"])
        return output.getvalue() + " ".join(events)

    def test_independent_gates_run_alongside_the_python_step(self) -> None:
        text = self.run_with(["tools.test_ci_paths"], overlap=True)
        self.assertIn("the other gates run alongside the Python step", text)
        self.assertRegex(text, r"unit-start publication-start|publication-start unit-start")

    def test_a_module_that_edits_tracked_files_runs_before_the_other_gates(self) -> None:
        data = contrib_check.ci_test_shards.load_weight_data()
        self.assertTrue(data.separate, "the weights name no module that edits tracked files")
        editor = f"tools.{sorted(data.separate[0])[0]}"
        text = self.run_with(["tools.test_ci_paths", editor], overlap=False)
        self.assertIn(f"the other gates run after the Python step: {editor} edit(s) tracked files", text)
        self.assertIn("unit-end publication-start", text)


class TestFixedGatesRunInABoundedPool(unittest.TestCase):
    """#3928: the fixed gates run in parallel with one another, never more at once than the bound
    (``DEFAULT_HEAVY_JOBS`` less the Python step's lanes, or ``CONTRIB_GATE_JOBS``), and the summary
    lists every gate once, in a fixed order, whatever order they finish in."""

    ORDER = ["ruff", "python-unittest", "strict-c-compile", "markdownlint", "documentation-freshness",
             "core-purity", "publication-policy", "publication-safety"]

    def run_gates(self, modules: list[str], *, env: dict[str, str] | None = None,
                  statuses: dict[str, str] | None = None) -> tuple[list[contrib_check.Gate], str, int, int]:
        """Run ``run`` with every gate replaced by one that sleeps (the later in the summary, the
        shorter, so they finish in reverse order).  Returns the gates, the output, and the most
        fixed gates and the most jobs of any kind seen running at once."""
        statuses = statuses or {}
        lock = threading.Lock()
        running = {"gates": 0, "all": 0}
        peaks = {"gates": 0, "all": 0}

        def enter(kind: str) -> None:
            with lock:
                running["all"] += 1
                peaks["all"] = max(peaks["all"], running["all"])
                if kind == "gate":
                    running["gates"] += 1
                    peaks["gates"] = max(peaks["gates"], running["gates"])

        def leave(kind: str) -> None:
            with lock:
                running["all"] -= 1
                if kind == "gate":
                    running["gates"] -= 1

        def fake(*names: str, seconds: float):
            def gate(*_args: object, **_kwargs: object):
                enter("gate")
                time.sleep(seconds)
                leave("gate")
                made = [contrib_check.Gate(name, statuses.get(name, contrib_check.PASS)) for name in names]
                return tuple(made) if len(made) > 1 else made[0]
            return gate

        def unit(_selected: list[str], classes: object = None) -> contrib_check.Gate:
            enter("unit")
            time.sleep(1.0)
            leave("unit")
            return contrib_check.Gate("python-unittest", statuses.get("python-unittest", contrib_check.PASS))

        selection = {module: None for module in modules}
        output = io.StringIO()
        clean = {key: value for key, value in os.environ.items()
                 if key not in (contrib_check.GATE_JOBS_ENV, contrib_check.UNIT_JOBS_ENV)}
        with mock.patch.dict(os.environ, {**clean, **(env or {})}, clear=True), \
                mock.patch.object(contrib_check, "changed_paths", return_value=["tools/demo.py"]), \
                mock.patch.object(contrib_check, "source_set_changes", return_value=[]), \
                mock.patch.object(contrib_check, "python_test_selection", return_value=selection), \
                mock.patch.object(contrib_check, "untested_changes", return_value=[]), \
                mock.patch.object(contrib_check, "ruff_gate", side_effect=fake("ruff", seconds=0.6)), \
                mock.patch.object(contrib_check, "unit_gate", side_effect=unit), \
                mock.patch.object(contrib_check, "c_gate", side_effect=fake("strict-c-compile", seconds=0.5)), \
                mock.patch.object(contrib_check, "markdown_gate", side_effect=fake("markdownlint", seconds=0.4)), \
                mock.patch.object(contrib_check, "docs_gate",
                                  side_effect=fake("documentation-freshness", seconds=0.3)), \
                mock.patch.object(contrib_check, "purity_gate", side_effect=fake("core-purity", seconds=0.2)), \
                mock.patch.object(contrib_check, "publication_gate",
                                  side_effect=fake("publication-policy", "publication-safety", seconds=0.1)), \
                redirect_stdout(output):
            gates = contrib_check.run("origin/main")
        return gates, output.getvalue(), peaks["gates"], peaks["all"]

    def test_without_test_modules_three_gates_run_at_once(self) -> None:
        gates, text, gate_peak, _ = self.run_gates([])
        self.assertEqual([gate.name for gate in gates], self.ORDER)
        self.assertEqual(gate_peak, contrib_check.DEFAULT_HEAVY_JOBS, text)
        self.assertIn("the fixed gates run at most 3 at once", text)

    def test_beside_the_python_step_the_bound_counts_its_lane(self) -> None:
        gates, text, gate_peak, all_peak = self.run_gates(["tools.test_ci_paths"])
        self.assertEqual([gate.name for gate in gates], self.ORDER)
        self.assertEqual(gate_peak, contrib_check.DEFAULT_HEAVY_JOBS - 1, text)
        self.assertEqual(all_peak, contrib_check.DEFAULT_HEAVY_JOBS, text)
        self.assertIn("the other gates run alongside the Python step, at most 2 at once", text)
        # Two light modules share one lane with both job settings unset.
        _gates, text, gate_peak, _ = self.run_gates(["tools.test_ci_paths", "tools.test_ci_required"])
        self.assertIn("at most 2 at once", text)
        self.assertEqual(gate_peak, 2, text)

        # Two parallel test lanes leave room for one gate.
        with mock.patch.object(contrib_check, "UNIT_SECONDS_PER_PROCESS", 0.001):
            _gates, text, gate_peak, _ = self.run_gates(
                ["tools.test_ci_paths", "tools.test_ci_required"], env={contrib_check.UNIT_JOBS_ENV: "2"})
        self.assertIn("at most 1 at once", text)
        self.assertEqual(gate_peak, 1, text)

    def test_the_environment_sets_the_bound(self) -> None:
        for raw, expected in (("1", 1), ("6", 6)):
            with self.subTest(raw=raw):
                gates, text, gate_peak, _ = self.run_gates([], env={contrib_check.GATE_JOBS_ENV: raw})
                self.assertEqual([gate.name for gate in gates], self.ORDER)
                self.assertEqual(gate_peak, expected, text)
        for raw in ("0", "-2", "two"):
            with self.subTest(raw=raw):
                gates, _text, gate_peak, _ = self.run_gates([], env={contrib_check.GATE_JOBS_ENV: raw})
                self.assertEqual([(gate.name, gate.status) for gate in gates], [("gate-jobs", contrib_check.FAIL)])
                self.assertIn(contrib_check.GATE_JOBS_ENV, gates[0].detail)
                self.assertEqual(gate_peak, 0, "no gate runs with a bad bound")

    def test_a_failure_in_any_parallel_gate_fails_the_run_once(self) -> None:
        for failing in self.ORDER:
            with self.subTest(failing=failing):
                gates, _text, _peak, _ = self.run_gates(["tools.test_ci_paths"],
                                                        statuses={failing: contrib_check.FAIL})
                self.assertEqual([gate.name for gate in gates], self.ORDER, "each gate reports exactly once")
                self.assertEqual([gate.name for gate in gates if gate.status == contrib_check.FAIL], [failing])
                with mock.patch.object(contrib_check, "run", return_value=gates), redirect_stdout(io.StringIO()) as out:
                    self.assertEqual(contrib_check.main([]), 1)
                self.assertIn(f"contrib-check: FAIL ({failing})", out.getvalue())

    def test_an_error_in_a_gate_reaches_the_caller(self) -> None:
        def broken() -> list[contrib_check.Gate]:
            raise RuntimeError("gate crashed")

        background = contrib_check._Background([lambda: [contrib_check.Gate("a", contrib_check.PASS)], broken], 2)
        with self.assertRaisesRegex(RuntimeError, "gate crashed"):
            background.result()
        self.assertEqual(contrib_check._Background([], 3).result(), [])


class TestGateStatusVocabulary(unittest.TestCase):
    def test_a_header_only_native_change_names_the_hosted_build(self) -> None:
        """The hosted classifier routes a header to native_runtime; the local NOT_RUN says so."""
        gate = contrib_check.c_gate(["src/core/nk_example.h"])
        self.assertEqual(gate.status, contrib_check.NOT_RUN)
        self.assertIn("native_runtime", gate.detail)
        self.assertIn("hosted CI", gate.detail)

    def test_a_changed_header_is_named_unchecked_and_ok_says_so(self) -> None:
        """Failing-before: a header-only change printed a bare NOT_RUN and `contrib-check: OK`."""
        header = "src/rt/recomp.h"
        self.assertTrue((ROOT / header).is_file())
        gate = contrib_check.c_gate([header])
        self.assertEqual(gate.status, contrib_check.NOT_RUN)
        self.assertTrue(gate.unchecked)
        self.assertIn(f"changed header(s) not compiled: {header}", gate.detail)
        out = io.StringIO()
        with mock.patch.object(contrib_check, "run", return_value=[gate]), redirect_stdout(out):
            self.assertEqual(contrib_check.main([]), 0)
        self.assertIn("NOT CHECKED here, although the change touches it: strict-c-compile", out.getvalue())
        # A surface the change does not touch is NOT_RUN without that line.
        out = io.StringIO()
        with mock.patch.object(contrib_check, "run", return_value=[contrib_check.c_gate(["docs/a.md"])]), \
                redirect_stdout(out):
            contrib_check.main([])
        self.assertNotIn("NOT CHECKED", out.getvalue())

    def test_an_untouched_surface_is_not_run_not_pass(self) -> None:
        self.assertEqual(contrib_check.c_gate(["docs/a.md"]).status, contrib_check.NOT_RUN)
        self.assertEqual(contrib_check.markdown_gate(["tools/a.py"]).status, contrib_check.NOT_RUN)
        self.assertEqual(contrib_check.ruff_gate([]).status, contrib_check.NOT_RUN)
        self.assertEqual(contrib_check.purity_gate(["docs/a.md"]).status, contrib_check.NOT_RUN)

    def test_mdx_is_markdown_for_both_markdown_gates(self) -> None:
        """Failing-before: both gates matched only .md and .markdown, while the hosted classifier
        (ci_paths._is_markdown) also counts .mdx, so a changed .mdx page was NOT_RUN locally."""
        page = "docs/page.mdx"
        self.assertTrue(contrib_check.ci_paths._is_markdown(page))
        with mock.patch.object(contrib_check, "find_tool", return_value=None):
            self.assertEqual(contrib_check.markdown_gate([page]).status, contrib_check.SKIP)
        passed = contrib_check.Gate("documentation-freshness", contrib_check.PASS)
        with mock.patch.object(contrib_check, "_run", return_value=passed) as run:
            self.assertEqual(contrib_check.docs_gate([page]).status, contrib_check.PASS)
        run.assert_called_once()

    def _markdownlint(self, root: Path, version: object) -> Path:
        folder: Path = root / contrib_check.MARKDOWNLINT_FOLDER
        folder.mkdir(parents=True, exist_ok=True)
        (folder / "package.json").write_text(
            json.dumps({"dependencies": {"markdownlint-cli2": version}}), encoding="utf-8")
        return folder / "node_modules" / "markdownlint-cli2" / "markdownlint-cli2-bin.mjs"

    def test_markdown_runs_the_installed_copy_of_the_version_hosted_ci_installs(self) -> None:
        """Failing-before (#5979): the gate read an npx line in ci.yml, which fetched the packages
        below markdownlint-cli2 without a hash."""
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(contrib_check, "ROOT", Path(tmp)), \
                mock.patch.object(contrib_check, "find_tool", side_effect=lambda name: name) as find, \
                mock.patch.object(contrib_check.subprocess, "run") as run:
            script = self._markdownlint(Path(tmp), "1.2.3")
            run.return_value = _Completed(0, "markdownlint-cli2 v1.2.3 (markdownlint v1.0.0)\n")
            # The development container has the program on PATH; an installed folder goes first.
            for command in (["markdownlint-cli2"], ["node", str(script)]):
                gate = contrib_check.markdown_gate(["docs/a.md", "tools/b.py", "page.mdx"])
                self.assertEqual(run.call_args.args[0], [*command, "--no-globs", "docs/a.md", "page.mdx"])
                self.assertEqual(gate.status, contrib_check.PASS, gate.detail)
                script.parent.mkdir(parents=True, exist_ok=True)
                script.write_text("", encoding="utf-8")

            # Another version still returns zero. Check the lint run itself.
            for banner in ("", "markdownlint-cli2 v1.2.30 (markdownlint v1.0.0)\n"):
                run.return_value = _Completed(0, banner)
                gate = contrib_check.markdown_gate(["docs/a.md"])
                self.assertEqual(gate.status, contrib_check.FAIL)
                self.assertIn("expected markdownlint-cli2 v1.2.3", gate.detail)
                self.assertIn("run npm ci --prefix .github/markdownlint", gate.detail)
            # A finding is not a wrong version.
            run.return_value = _Completed(1, "markdownlint-cli2 v1.2.3 (markdownlint v1.0.0)\n", "a.md:1 MD001")
            gate = contrib_check.markdown_gate(["docs/a.md"])
            self.assertEqual(gate.status, contrib_check.FAIL)
            self.assertNotIn("npm ci", gate.detail)

            # Nothing installed: the gate says how, and fetches nothing.
            script.unlink()
            run.reset_mock()
            find.side_effect = lambda name: name if name == "node" else None
            gate = contrib_check.markdown_gate(["docs/a.md"])
            self.assertEqual(gate.status, contrib_check.FAIL)
            self.assertIn("run npm ci --prefix .github/markdownlint", gate.detail)
            run.assert_not_called()

    def test_markdown_refuses_a_missing_or_inexact_version(self) -> None:
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(contrib_check, "ROOT", Path(tmp)), \
                mock.patch.object(contrib_check, "find_tool", side_effect=lambda name: name), \
                mock.patch.object(contrib_check, "_run") as run:
            package = Path(tmp) / contrib_check.MARKDOWNLINT_FOLDER / "package.json"
            for version in (None, "latest", "^1.2.3", "1.2", 1, "text", "[]"):
                with self.subTest(version=version):
                    if version is not None:
                        self._markdownlint(Path(tmp), version)
                    if version in ("text", "[]"):
                        package.write_text(str(version), encoding="utf-8")
                    gate = contrib_check.markdown_gate(["docs/a.md"])
                    self.assertEqual(gate.status, contrib_check.FAIL)
                    self.assertIn("package.json", gate.detail)
            run.assert_not_called()

    def test_a_runtime_change_runs_the_core_purity_gate(self) -> None:
        gate = contrib_check.purity_gate(["src/rt/hle.c"])
        self.assertEqual(gate.name, "core-purity")
        self.assertEqual(gate.status, contrib_check.PASS, gate.detail)

    def test_a_missing_tool_is_skipped_rather_than_passed(self) -> None:
        with mock.patch.object(contrib_check.shutil, "which", return_value=None):
            gate = contrib_check.markdown_gate(["docs/a.md"])
        self.assertEqual(gate.status, contrib_check.SKIP)

    def test_a_failing_command_fails_with_its_own_output(self) -> None:
        with mock.patch.object(
            contrib_check.subprocess, "run",
            return_value=_Completed(1, "", "boom: something is wrong"),
        ):
            gate = contrib_check.ruff_gate(["tools/a.py"])
        self.assertEqual(gate.status, contrib_check.FAIL)
        self.assertIn("boom", gate.detail)

    def test_a_byte_that_is_not_text_does_not_end_the_check(self) -> None:
        """Failing-before (#5963): the output was decoded strictly, so one such byte raised
        UnicodeDecodeError out of the gate and every other result was lost."""
        script = "import sys; sys.stdout.buffer.write(b'odd \\x81\\xff byte\\n'); sys.exit(int(sys.argv[1]))"
        failed = contrib_check._run("odd", [sys.executable, "-c", script, "3"], timeout=60)
        self.assertEqual(failed.status, contrib_check.FAIL)
        self.assertIn("odd \ufffd\ufffd byte", failed.detail)
        passed = contrib_check._run("odd", [sys.executable, "-c", script, "0"], timeout=60)
        self.assertEqual(passed.status, contrib_check.PASS)
        # The summary prints on a console whose encoding has no such character, too.
        console = io.TextIOWrapper(io.BytesIO(), encoding="cp1252")
        with mock.patch.object(contrib_check, "run", return_value=[failed]), redirect_stdout(console):
            self.assertEqual(contrib_check.main([]), 1)
        console.flush()
        self.assertIn(b"contrib-check: FAIL (odd)", console.buffer.getvalue())  # type: ignore[attr-defined]

    def test_a_timeout_is_a_failure_not_a_skip(self) -> None:
        with mock.patch.object(
            contrib_check.subprocess, "run",
            side_effect=subprocess.TimeoutExpired(cmd="ruff", timeout=1),
        ):
            gate = contrib_check.ruff_gate(["tools/a.py"])
        self.assertEqual(gate.status, contrib_check.FAIL)
        self.assertIn("timed out", gate.detail)


class TestUnittestFailureReporting(unittest.TestCase):
    def invoke(self, modules: dict[str, str], changed: tuple[str, ...] = ()) -> tuple[int, str]:
        # A process the gate failed to stop must fail an assertion, not the directory's removal.
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            root = Path(directory)
            (root / "tools").mkdir()
            (root / "tools" / "__init__.py").touch()
            paths = []
            for name, source in modules.items():
                relative = f"tools/{name}.py"
                (root / relative).write_text(dedent(source), encoding="utf-8")
                paths.append(relative)
            paths.extend(changed)
            unrelated = contrib_check.Gate("other-gate", contrib_check.NOT_RUN)
            output = io.StringIO()
            with (
                mock.patch.object(contrib_check, "ROOT", root),
                mock.patch.object(contrib_check, "changed_paths", return_value=paths),
                mock.patch.object(contrib_check, "GATE_PYTHON", sys.executable),
                mock.patch.object(contrib_check, "ruff_gate", return_value=unrelated),
                mock.patch.object(contrib_check, "publication_gate", return_value=(unrelated, unrelated)),
                redirect_stdout(output),
            ):
                status = contrib_check.main(["--base", "HEAD"])
            return status, output.getvalue()

    def test_a_module_that_does_not_parse_is_one_named_failure(self) -> None:
        """Failing-before (#5963): the search for the readers of a changed source parses each test
        module that mentions its name, and one syntax error there ended the check with a traceback."""
        good = """
            import unittest

            class Good(unittest.TestCase):
                SOURCE = "tests/native/shared_unit.c"

                def test_it(self):
                    pass
        """
        status, output = self.invoke(
            {"test_broken": "SOURCE = 'tests/native/shared_unit.c'\ndef oops(:\n", "test_good": good},
            ("tests/native/shared_unit.c",))
        self.assertEqual(status, 1)
        failures = [line for line in output.splitlines() if line.startswith("  FAIL ")]
        self.assertEqual(len(failures), 1, output)
        self.assertIn("[tools.test_broken]", failures[0])
        self.assertIn("SyntaxError", output)
        self.assertRegex(output, r"unittest: tools\.test_good PASS")
        self.assertIn("contrib-check: FAIL (python-unittest)", output)

    def test_a_broken_module_that_did_not_change_is_run_and_named(self) -> None:
        broken = "SOURCE = 'src/rt/driver.c'  # tools/table.json\ndef oops(:\n"
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            (root / "tools").mkdir()
            (root / "tools" / "test_broken.py").write_text(broken, encoding="utf-8")
            (root / "tools" / "test_bytes.py").write_bytes(b"SOURCE = 'src/rt/driver.c'  # \xff\n")
            found = contrib_check._source_test_classes(["src/rt/driver.c"], root)
            self.assertEqual(found, {"tools.test_broken": None, "tools.test_bytes": None})
            self.assertEqual(contrib_check._tools_data_tests_for_paths(["tools/table.json"], root),
                             {"tools.test_broken"})

    def test_a_broken_module_that_reads_a_document_runs_whole(self) -> None:
        """Failing-before (#5963): only a module with a document review is parsed for a document, and a
        syntax error in it ended the check."""
        reviewed = next(name for name, review in contrib_check.NARROWABLE_MODULES.items()
                        if review.document_drop and not review.sole_document)
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            (root / "tools").mkdir()
            (root / (reviewed.replace(".", "/") + ".py")).write_text(
                "PAGE = 'docs/SETUP.md'\ndef oops(:\n", encoding="utf-8")
            self.assertEqual(contrib_check._document_test_classes(["docs/SETUP.md"], root), {reviewed: None})

    def test_names_real_failures_outside_the_summary_tail(self) -> None:
        with mock.patch.dict(os.environ, {"PYTHON_COLORS": "1"}):
            status, output = self.invoke({
                "test_reporting_early": """
                    import unittest


                    class Early(unittest.TestCase):
                        def test_failure(self):
                            print("=" * 70)
                            print("FAIL: test_noise (tools.test_reporting_early.Early.test_noise)")
                            self.fail("EARLY_TRACEBACK_DETAIL")

                        def test_subtests(self):
                            for value in ("SUBTEST_PRIVATE_A", "SUBTEST_PRIVATE_B"):
                                with self.subTest(value=value):
                                    self.fail("subtest failed")
                """,
                "test_reporting_late": """
                    import unittest


                    class Late(unittest.TestCase):
                        def test_error(self):
                            raise RuntimeError("isolated synthetic error")
                """,
            })
        self.assertEqual(status, 1, output)
        # Each module runs in its own process, so each reports its own summary.
        plain = re.sub(r"\x1b\[[0-9;]*m", "", output)
        self.assertIn("[tools.test_reporting_early] ", plain)
        self.assertIn("Ran 2 tests", plain)
        self.assertIn("FAILED (failures=3)", plain)
        self.assertIn("[tools.test_reporting_late] ", plain)
        self.assertIn("Ran 1 test ", plain)
        self.assertIn("FAILED (errors=1)", plain)
        self.assertIn("contrib-check: FAIL (python-unittest)", output)
        for line in (
            "    ERROR: tools.test_reporting_late.Late.test_error",
            "    FAIL: tools.test_reporting_early.Early.test_failure",
            "    FAIL: tools.test_reporting_early.Early.test_subtests",
        ):
            self.assertEqual(output.splitlines().count(line), 1, output)
        for hidden in ("EARLY_TRACEBACK_DETAIL", "SUBTEST_PRIVATE", "test_noise"):
            self.assertNotIn(hidden, output)

    def test_named_setup_error_survives_missing_unittest_footer(self) -> None:
        stderr = "\n".join((
            "=" * 70,
            "ERROR: setUpClass (tools.test_reporting_fixture.Container)",
            "-" * 70,
            "fake detail the six-line excerpt omits",
            "line one", "line two", "line three", "line four", "line five", "line six",
        ))
        with (
            mock.patch.object(contrib_check, "_bounded_process", return_value=_Completed(1, "", stderr)),
            redirect_stdout(io.StringIO()),
        ):
            gate = contrib_check.unit_gate(["tools.test_reporting_fixture"])
        self.assertEqual(gate.status, contrib_check.FAIL)
        self.assertEqual(
            gate.detail.splitlines(),
            ["line one | line two | line three | line four | line five | line six",
             "    ERROR: tools.test_reporting_fixture.Container",
             "    exited with status 1 before unittest's result"],
        )

    def test_early_exit_without_result_keeps_exit_detail(self) -> None:
        status, output = self.invoke({"test_reporting_exit": "raise SystemExit(7)\n"})
        self.assertEqual(status, 1, output)
        self.assertIn("python-unittest -- exit 7", output)
        self.assertIn("contrib-check: FAIL (python-unittest)", output)

    def test_success_keeps_one_concise_gate_line(self) -> None:
        status, output = self.invoke({
            "test_reporting_pass": """
                import unittest


                class Passing(unittest.TestCase):
                    def test_pass(self):
                        self.assertTrue(True)
            """,
        })
        self.assertEqual(status, 0, output)
        self.assertEqual(
            [line for line in output.splitlines() if "python-unittest" in line],
            ["  PASS           python-unittest"],
            output,
        )
        self.assertIn("contrib-check: OK", output)

    def test_a_module_whose_every_test_skips_is_skip_not_pass(self) -> None:
        """Failing-before (#3658): unittest ends a wholly skipped module with `OK (skipped=N)`, and
        the gate read that as PASS and dropped the reason."""
        for name, source, reason in (
            ("test_reporting_skipped_class", """
                import unittest


                @unittest.skip("synthetic class unavailable")
                class Skipped(unittest.TestCase):
                    def test_one(self):
                        pass

                    def test_two(self):
                        \"\"\"A docstring moves the result to its own line.\"\"\"
            """, "synthetic class unavailable"),
            ("test_reporting_skipped_module", """
                import unittest


                def setUpModule():
                    raise unittest.SkipTest("synthetic module unavailable")


                class Never(unittest.TestCase):
                    def test_one(self):
                        pass
            """, "synthetic module unavailable"),
        ):
            with self.subTest(name=name):
                status, output = self.invoke({name: source})
                lines = [line for line in output.splitlines() if line.split()[1:2] == ["python-unittest"]]
                self.assertEqual(len(lines), 1, output)
                self.assertTrue(lines[0].startswith("  SKIP           python-unittest -- "), output)
                self.assertIn(f"tools.{name}: every test skipped: {reason}", lines[0])
                self.assertIn(f"unittest: tools.{name} SKIP", output)
                # The summary names it as it names a gate whose tool is missing: not a pass.
                self.assertIn("  SKIPPED (a skipped gate is not a pass): python-unittest", output)
                self.assertEqual(status, 0, output)

    def test_a_module_that_runs_tests_passes_with_some_skipped(self) -> None:
        status, output = self.invoke({
            "test_reporting_partly_skipped": """
                import unittest


                @unittest.skip("synthetic class unavailable")
                class Skipped(unittest.TestCase):
                    def test_one(self):
                        pass


                class Running(unittest.TestCase):
                    def test_runs(self):
                        pass

                    def test_subtests(self):
                        for value in (1, 2):
                            with self.subTest(value=value):
                                if value == 2:
                                    self.skipTest("synthetic subtest unavailable")
            """,
        })
        self.assertEqual(status, 0, output)
        self.assertIn("  PASS           python-unittest", output)
        self.assertIn("contrib-check: OK", output)

    def test_a_skip_count_the_gate_cannot_read_is_not_a_pass(self) -> None:
        """#3658 review: output on stderr splits a test's `-v` skip line, and a reason that is not a
        string has no quotes.  When the skips read here do not account for unittest's own count and
        could cover every test, the gate cannot tell whether one ran, so it must not say PASS."""
        noisy = """
                import subprocess
                import sys
                import unittest


                class Noisy(unittest.TestCase):
                    {extra}
                    def test_noisy(self):
                        {noise}
                        self.skipTest("synthetic noisy skip")
            """
        for name, source, detail in (
            ("test_reporting_noisy_skip",
             noisy.format(extra="", noise='sys.stderr.write("noise\\n")'),
             "cannot tell whether any test ran: unittest reported 1 skip(s) in 1 test(s), "
             "and 0 skip line(s) could be read"),
            ("test_reporting_child_noise_skip",
             noisy.format(extra="", noise='subprocess.run([sys.executable, "-c", '
                                          '"import sys; sys.stderr.write(\'child\\\\n\')"])'),
             "cannot tell whether any test ran"),
            ("test_reporting_mixed_noise_skip",
             noisy.format(extra='@unittest.skip("synthetic decorator skip")\n'
                                '                    def test_quiet(self):\n'
                                '                        pass\n',
                          noise='sys.stderr.write("noise\\n")'),
             "unittest reported 2 skip(s) in 2 test(s), and 1 skip line(s) could be read"),
            ("test_reporting_int_reason_skip", """
                import unittest


                class Odd(unittest.TestCase):
                    @unittest.skipIf(True, 42)
                    def test_odd(self):
                        pass
            """, "every test skipped: 42"),
        ):
            with self.subTest(name=name):
                status, output = self.invoke({name: source})
                lines = [line for line in output.splitlines() if line.split()[1:2] == ["python-unittest"]]
                self.assertEqual(len(lines), 1, output)
                self.assertTrue(lines[0].startswith("  SKIP           python-unittest -- "), output)
                self.assertIn(f"tools.{name}: ", lines[0])
                self.assertIn(detail, lines[0])
                self.assertIn("  SKIPPED (a skipped gate is not a pass): python-unittest", output)
                self.assertEqual(status, 0, output)

    def test_a_skip_that_leaves_a_test_running_is_a_pass(self) -> None:
        """#3658 review: one test that runs is enough for PASS, however close the skips come.  Each
        module has exactly one test that runs, beside a skipped test, a skipped tearDownClass (also
        of a class defined in a function, whose name holds `<locals>`, fourth review round) or a
        skipped subtest, so counting any of those as a whole test, or allowing one test too few,
        turns it into SKIP."""
        for name, source in (
            ("test_reporting_one_of_two_skipped", """
                import unittest


                class Half(unittest.TestCase):
                    def test_runs(self):
                        pass

                    @unittest.skip("synthetic decorator skip")
                    def test_skipped(self):
                        pass
            """),
            ("test_reporting_teardown_skipped", """
                import unittest


                class Torn(unittest.TestCase):
                    @classmethod
                    def tearDownClass(cls):
                        raise unittest.SkipTest("synthetic teardown skip")

                    def test_runs(self):
                        pass
            """),
            ("test_reporting_local_class_teardown_skipped", """
                import unittest


                def make():
                    class Local(unittest.TestCase):
                        @classmethod
                        def tearDownClass(cls):
                            raise unittest.SkipTest("synthetic teardown skip")

                        def test_runs(self):
                            pass

                    return Local


                Exported = make()
            """),
            ("test_reporting_one_subtest_skipped", """
                import unittest


                class Partly(unittest.TestCase):
                    def test_subtests(self):
                        for value in (1, 2):
                            with self.subTest(value=value):
                                if value == 2:
                                    self.skipTest("synthetic subtest skip")
            """),
        ):
            with self.subTest(name=name):
                status, output = self.invoke({name: source})
                self.assertIn("  PASS           python-unittest", output)
                self.assertIn("contrib-check: OK", output)
                self.assertEqual(status, 0, output)

    def test_a_skip_line_that_is_not_a_test_s_own_leaves_a_pass(self) -> None:
        """Failing-before (#3658 review, second round): two modules whose one test ran were SKIP.
        Under a docstring unittest prints a subtest's result on an unindented line, below the
        subtest's indented name, and that line was counted as a skipped test (`every test skipped`).
        After an expected failure unittest prints a fixture's skip with no name at all, so the line
        was not read (`cannot tell`), although an expected failure is itself a test that ran."""
        for name, source in (
            ("test_reporting_docstring_subtest_skipped", """
                import unittest


                class Partly(unittest.TestCase):
                    def test_subtests(self):
                        \"\"\"A docstring moves each subtest's result to a line of its own.\"\"\"
                        for value in (1, 2):
                            with self.subTest(value=value):
                                if value == 2:
                                    self.skipTest("synthetic subtest skip")
            """),
            ("test_reporting_expected_failure_then_class_skip", """
                import unittest


                class A(unittest.TestCase):
                    @unittest.expectedFailure
                    def test_fails_as_expected(self):
                        self.fail("synthetic expected failure")


                class B(unittest.TestCase):
                    @classmethod
                    def setUpClass(cls):
                        raise unittest.SkipTest("synthetic class skip")

                    def test_never_starts(self):
                        pass
            """),
        ):
            with self.subTest(name=name):
                status, output = self.invoke({name: source})
                self.assertIn(f"  unittest: tools.{name} PASS in ", output)
                self.assertIn("  PASS           python-unittest", output)
                self.assertNotIn("SKIPPED", output)
                self.assertIn("contrib-check: OK", output)
                self.assertEqual(status, 0, output)

    def test_a_skipped_test_is_counted_wherever_its_result_line_stands(self) -> None:
        """The other side of the test above: a test skipped whole is still counted when its result
        is on the docstring's line, also when that docstring begins like a fixture's header (#3658
        review, third round), when the line above its own is indented (a warning's second line,
        say), and when its class's tearDownClass then raises SkipTest too."""
        for name, source, detail in (
            ("test_reporting_skipped_below_indented_stderr", """
                import sys
                import unittest


                class Warned(unittest.TestCase):
                    @classmethod
                    def setUpClass(cls):
                        sys.stderr.write("synthetic.py:1: UserWarning: synthetic\\n  warnings.warn('synthetic')\\n")
                        sys.stderr.flush()

                    def test_skipped(self):
                        self.skipTest("synthetic body skip")
            """, "every test skipped: synthetic body skip"),
            ("test_reporting_docstring_test_skipped", """
                import unittest


                class Whole(unittest.TestCase):
                    def test_skipped(self):
                        \"\"\"A docstring moves the test's result to a line of its own.\"\"\"
                        self.skipTest("synthetic body skip")
            """, "every test skipped: synthetic body skip"),
            ("test_reporting_fixture_like_docstring_skipped", """
                import unittest


                class Described(unittest.TestCase):
                    @unittest.skip("optional fixture unavailable")
                    def test_skipped(self):
                        \"\"\"setUpClass (when an optional fixture is unavailable).\"\"\"
            """, "every test skipped: optional fixture unavailable"),
            ("test_reporting_fixture_header_docstring_skipped", """
                import unittest


                class Described(unittest.TestCase):
                    @unittest.skip("optional fixture unavailable")
                    def test_skipped(self):
                        \"\"\"setUpClass (synthetic.Fixture)\"\"\"
            """, "every test skipped: optional fixture unavailable"),
            ("test_reporting_local_fixture_header_docstring_skipped", """
                import unittest


                def make():
                    class Local(unittest.TestCase):
                        @unittest.skip("optional fixture unavailable")
                        def test_skipped(self):
                            \"\"\"setUpClass (synthetic.Fixture)\"\"\"

                    return Local


                Exported = make()
            """, "every test skipped: optional fixture unavailable"),
            ("test_reporting_skipped_test_and_teardown", """
                import unittest


                class Torn(unittest.TestCase):
                    @classmethod
                    def tearDownClass(cls):
                        raise unittest.SkipTest("synthetic teardown skip")

                    def test_skipped(self):
                        self.skipTest("synthetic body skip")
            """, "every test skipped: synthetic body skip; synthetic teardown skip"),
        ):
            with self.subTest(name=name):
                status, output = self.invoke({name: source})
                lines = [line for line in output.splitlines() if line.split()[1:2] == ["python-unittest"]]
                self.assertEqual(len(lines), 1, output)
                self.assertEqual(lines[0], f"  SKIP           python-unittest -- tools.{name}: {detail}", output)
                self.assertIn("  SKIPPED (a skipped gate is not a pass): python-unittest", output)
                self.assertEqual(status, 0, output)

    @staticmethod
    @contextmanager
    def _timed_unit_gate() -> Iterator[list[float]]:
        """Time the Python step alone: path classification before it is slow on a WSL /mnt mount."""
        elapsed: list[float] = []
        unit_gate = contrib_check.unit_gate

        def timed(modules: list[str], classes: dict[str, tuple[str, ...]] | None = None) -> contrib_check.Gate:
            started = time.monotonic()
            try:
                return unit_gate(modules, classes=classes)
            finally:
                elapsed.append(time.monotonic() - started)

        with mock.patch.object(contrib_check, "unit_gate", side_effect=timed):
            yield elapsed

    def test_a_hung_module_is_stopped_with_everything_it_started_and_named(self) -> None:
        """#3159: a hung test fails the gate by module and test, within its limit, tree and all.

        The module starts a child that keeps the test process's stdout and stderr and writes a
        heartbeat, as the player or Make does under ``tools.test_player_package_route``, then
        hangs.  Failing before: on Windows the gate killed only the ``unittest`` process and then
        read its pipes to their end, which waited for the child (about a minute here, without
        a limit in general); on POSIX it returned, but left the child running.
        """
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            heartbeat = Path(directory) / "heartbeat"
            self.addCleanup(_kill_heartbeat, heartbeat)
            with (
                mock.patch.object(contrib_check, "UNIT_MIN_TIMEOUT", 8),
                mock.patch.object(contrib_check, "UNIT_STOP_SECONDS", 10, create=True),
                self._timed_unit_gate() as elapsed,
            ):
                status, output = self.invoke({
                    "test_reporting_hang": f"""
                        import subprocess
                        import sys
                        import time
                        import unittest

                        HEARTBEAT = {str(heartbeat)!r}
                        CHILD = {_HEARTBEAT_CHILD!r}


                        class Hang(unittest.TestCase):
                            def test_finishes(self):
                                pass

                            def test_hangs(self):
                                # The child keeps this process's stdout and stderr, as a player does.
                                subprocess.Popen([sys.executable, "-c", CHILD, HEARTBEAT],
                                                 stdout=sys.__stdout__, stderr=sys.__stderr__)
                                time.sleep(600)
                    """,
                })
            self.assertEqual(status, 1, output)
            self.assertLess(elapsed[0], 45, output)
            self.assertTrue(heartbeat.is_file(), "the child never started")
            self.assertTrue(_heartbeat_stopped(heartbeat), "the hung module's child is still running")
            self.assertIn("UNITTEST_TIME_LIMIT: tools.test_reporting_hang", output)
            self.assertIn("did not finish within 8s of its own start; its processes were stopped", output)
            self.assertIn("the last test it started: tools.test_reporting_hang.Hang.test_hangs", output)
            self.assertIn("contrib-check: FAIL (python-unittest)", output)

    def test_a_passing_module_does_not_wait_for_a_process_holding_its_output(self) -> None:
        """#3159 review: a process a passing module leaves behind does not hold the gate.

        The test starts a child that keeps its stdout and stderr for a minute and, on POSIX,
        leaves the test's process group, so stopping the group cannot reach it.  Failing before:
        the gate read the module's output through pipes until every holder let go, so it waited
        out the child (and, past the limit, waited without one).  The output now goes to files.
        On Windows the child is inside the module's job object and is stopped with it.
        """
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            heartbeat = Path(directory) / "heartbeat"
            self.addCleanup(_kill_heartbeat, heartbeat)
            with self._timed_unit_gate() as elapsed:
                status, output = self.invoke({
                    "test_reporting_holder": f"""
                        import subprocess
                        import sys
                        import time
                        import unittest

                        HEARTBEAT = {str(heartbeat)!r}
                        CHILD = {_HEARTBEAT_CHILD!r}


                        class Leaves(unittest.TestCase):
                            def test_leaves_a_holder(self):
                                escape = {{}} if sys.platform == "win32" else {{"start_new_session": True}}
                                subprocess.Popen([sys.executable, "-c", CHILD, HEARTBEAT],
                                                 stdout=sys.__stdout__, stderr=sys.__stderr__, **escape)
                                deadline = time.monotonic() + 30
                                while not __import__("pathlib").Path(HEARTBEAT).is_file():
                                    self.assertLess(time.monotonic(), deadline, "the child never started")
                                    time.sleep(0.05)
                    """,
                })
            self.assertEqual(status, 0, output)
            self.assertLess(elapsed[0], 30, output)
            self.assertIn("  PASS           python-unittest", output)
            if sys.platform == "win32":
                self.assertTrue(_heartbeat_stopped(heartbeat), "the module's leftover child is still running")

    def test_a_process_that_dies_in_a_test_is_named_with_its_exit_status(self) -> None:
        """#3159 review: a test process that ends without unittest's result says how it ended.

        Failing before: a process that exited 0 in the middle of a test passed the gate, and one
        that exited 3 showed only its last output line.
        """
        for code in (0, 3):
            with self.subTest(code=code):
                status, output = self.invoke({
                    "test_reporting_dies": f"""
                        import os
                        import unittest


                        class Dies(unittest.TestCase):
                            def test_dies(self):
                                os._exit({code})
                    """,
                })
                self.assertEqual(status, 1, output)
                self.assertIn("contrib-check: FAIL (python-unittest)", output)
                self.assertIn(f"    exited with status {code} before unittest's result; the last test it "
                              "started: tools.test_reporting_dies.Dies.test_dies", output)

    def test_a_non_zero_exit_after_unittests_ok_line_fails(self) -> None:
        """#3296: a module whose process exits non-zero after unittest printed OK fails the gate.

        Mutation pinned: passing a module on its OK line alone, whatever its exit status.
        """
        status, output = self.invoke({
            "test_reporting_late_exit": """
                import atexit
                import os
                import unittest

                # Runs after unittest has printed its summary and OK.
                atexit.register(os._exit, 3)


                class Passes(unittest.TestCase):
                    def test_pass(self):
                        pass
            """,
        })
        self.assertEqual(status, 1, output)
        self.assertIn("contrib-check: FAIL (python-unittest)", output)
        self.assertNotIn("  PASS           python-unittest", output)

    def test_a_failed_stop_of_a_timed_out_module_is_reported(self) -> None:
        """#3296: when a timed-out module's processes cannot be stopped, the failure says so.

        Mutation pinned: reporting "its processes were stopped" whatever the stop returned.
        """
        real_stop = contrib_check._TestProcess.stop
        calls: list[object] = []

        def stop_fails_first(test: contrib_check._TestProcess) -> str | None:
            calls.append(test)
            if len(calls) == 1:
                return "simulated stop failure"
            # The stop at the module's end, so nothing is left running.
            stopped: str | None = real_stop(test)
            return stopped

        with (
            mock.patch.object(contrib_check._TestProcess, "stop", stop_fails_first),
            mock.patch.object(contrib_check, "UNIT_MIN_TIMEOUT", 3),
            mock.patch.object(contrib_check, "UNIT_STOP_SECONDS", 1),
        ):
            status, output = self.invoke({
                "test_reporting_stuck": """
                    import time
                    import unittest


                    class Stuck(unittest.TestCase):
                        def test_waits(self):
                            time.sleep(600)
                """,
            })
        self.assertEqual(status, 1, output)
        self.assertIn("did not finish within 3s of its own start; "
                      "stopping its processes failed (simulated stop failure)", output)
        self.assertNotIn("its processes were stopped", output)


class TestModuleProcessLifecycle(unittest.TestCase):
    """#3296: follow-ups to the per-module process stops of #3278."""

    def tearDown(self) -> None:
        contrib_check._UNIT_INTERRUPTED.clear()

    def test_an_interrupt_while_a_module_process_is_created_stops_it(self) -> None:
        """An interrupt between the start check and the process's registration still stops it.

        The interrupt (what the gate's main thread does on Ctrl+C or SIGTERM: set the flag, stop
        the processes registered) comes after the process is created and before it is
        registered.  Failing before: the new module was missed and ran on to its limit, so the
        step reported a time limit instead of the interrupt.
        """
        real_init = contrib_check._TestProcess.__init__
        created: list[contrib_check._TestProcess] = []

        def interrupted_while_created(test: contrib_check._TestProcess, *args: object, **kwargs: object) -> None:
            real_init(test, *args, **kwargs)  # type: ignore[arg-type]
            created.append(test)
            contrib_check._UNIT_INTERRUPTED.set()
            contrib_check._stop_live_test_processes()

        started = time.monotonic()
        with (
            mock.patch.object(contrib_check._TestProcess, "__init__", interrupted_while_created),
            mock.patch.object(contrib_check, "UNIT_STOP_SECONDS", 5),
            self.assertRaises(contrib_check._UnitInterrupted),
        ):
            contrib_check._bounded_process([sys.executable, "-c", "import time; time.sleep(600)"], timeout=8)
        self.assertLess(time.monotonic() - started, 6)
        self.assertEqual(len(created), 1)
        try:
            created[0].process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            created[0].process.kill()
            self.fail("the module's process is still running after the interrupt")

    def test_a_module_that_ends_normally_leaves_no_process_behind(self) -> None:
        """A process a module leaves behind in its own group (POSIX) or job (Windows) is stopped
        when the module ends.

        Mutation pinned on POSIX: no stop at a module's normal end.  On Windows closing the job
        also ends it.
        """
        starter = (
            "import pathlib, subprocess, sys, time\n"
            "subprocess.Popen([sys.executable, '-c', sys.argv[1], sys.argv[2]],\n"
            "                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)\n"
            "beat = pathlib.Path(sys.argv[2])\n"
            "deadline = time.monotonic() + 30\n"
            "while not beat.is_file() and time.monotonic() < deadline:\n"
            "    time.sleep(0.05)\n"
        )
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            heartbeat = Path(directory) / "heartbeat"
            self.addCleanup(_kill_heartbeat, heartbeat)
            result = contrib_check._bounded_process(
                [sys.executable, "-c", starter, _HEARTBEAT_CHILD, str(heartbeat)], timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue(heartbeat.is_file(), "the child never started")
            self.assertTrue(_heartbeat_stopped(heartbeat), "the module's leftover child is still running")

    def test_the_step_restores_the_signal_handlers_it_replaced(self) -> None:
        """SIGTERM (and SIGBREAK on Windows) are the caller's own again once the step ends.

        Mutation pinned: leaving the step's interrupt handler installed.
        """
        handled = [sig for sig in (getattr(signal, "SIGTERM", None), getattr(signal, "SIGBREAK", None)) if sig]
        self.assertTrue(handled)

        def caller_handler(_signum: int, _frame: object) -> None:
            pass

        for sig in handled:
            self.addCleanup(signal.signal, sig, signal.signal(sig, caller_handler))
        data = contrib_check.ci_test_shards.parse_weight_data(
            {"default_seconds": 0.5, "weights": {"test_a": 1.0}, "separate": []})
        with (
            mock.patch.object(contrib_check.ci_test_shards, "load_weight_data", return_value=data),
            mock.patch.object(contrib_check, "_bounded_process", return_value=_Completed(0, "", _PASSED)),
            redirect_stdout(io.StringIO()),
        ):
            gate = contrib_check.unit_gate(["tools.test_a"])
        self.assertEqual(gate.status, contrib_check.PASS, gate.detail)
        for sig in handled:
            self.assertIs(signal.getsignal(sig), caller_handler, sig)


class TestInterruptStopsTheStep(unittest.TestCase):
    """#3159 review: an interrupted step starts no further module and stops every module running.

    A real gate process runs two modules: the first starts a heartbeat child and waits, the
    second only records that it started.  The step is interrupted while the first runs.  Failing
    before: Ctrl+C reached the gate's main thread while it waited for its pool, which waited for
    the running module, and then the lane started the next one; SIGTERM ended the gate and left
    the module and its child running.
    """

    DRIVER = """
        import _thread
        import pathlib
        import signal
        import sys
        import threading
        import time

        sys.path.insert(0, sys.argv[1])
        import contrib_check

        # A shell can start its background jobs (CI's quick test lanes) with SIGINT ignored, and
        # their children inherit that. A gate started from a terminal has the default handler.
        signal.signal(signal.SIGINT, signal.default_int_handler)

        root = pathlib.Path(sys.argv[2])
        contrib_check.ROOT = root
        contrib_check.GATE_PYTHON = sys.executable
        if sys.argv[3] == "main":
            # What Ctrl+C does to the gate: KeyboardInterrupt in its main thread, here once the
            # first module's child is running.
            def interrupt():
                while not (root / "heartbeat").is_file():
                    time.sleep(0.05)
                _thread.interrupt_main()
            threading.Thread(target=interrupt, daemon=True).start()
        # Record every test process the gate creates, by module, before it starts.
        create = contrib_check._TestProcess.__init__
        def record(self, command, *args, **kwargs):
            with open(root / "started", "a", encoding="utf-8") as started:
                started.write(command[-1] + "\\n")
            create(self, command, *args, **kwargs)
        contrib_check._TestProcess.__init__ = record
        gate = contrib_check.unit_gate(["tools.test_hold_a", "tools.test_hold_b"])
        raise SystemExit(0 if gate.status == contrib_check.PASS else 1)
    """
    HOLD_A = """
        import pathlib
        import subprocess
        import sys
        import time
        import unittest

        ROOT = pathlib.Path(__file__).resolve().parent.parent


        class HoldA(unittest.TestCase):
            def test_holds(self):
                subprocess.Popen([sys.executable, "-c", {child!r}, str(ROOT / "heartbeat")],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                time.sleep(600)
    """
    HOLD_B = """
        import pathlib
        import unittest


        class HoldB(unittest.TestCase):
            def test_starts(self):
                (pathlib.Path(__file__).resolve().parent.parent / "b-started").write_text("b")
    """

    def interrupt(self, mode: str) -> None:
        directory = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        (root / "tools").mkdir()
        (root / "tools" / "__init__.py").touch()
        (root / "tools" / "test_hold_a.py").write_text(
            dedent(self.HOLD_A).format(child=_HEARTBEAT_CHILD), encoding="utf-8")
        (root / "tools" / "test_hold_b.py").write_text(dedent(self.HOLD_B), encoding="utf-8")
        (root / "driver.py").write_text(dedent(self.DRIVER), encoding="utf-8")
        heartbeat = root / "heartbeat"
        self.addCleanup(_kill_heartbeat, heartbeat)
        # The gate leads a console process group (Windows) or a session (POSIX) of its own, as
        # it does when started from a terminal, so the event or signal reaches it and its modules.
        command = [sys.executable, str(root / "driver.py"), str(ROOT / "tools"), str(root), mode]
        if sys.platform == "win32":
            gate = subprocess.Popen(command, cwd=root, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                    creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
        else:
            gate = subprocess.Popen(command, cwd=root, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                    start_new_session=True)
        self.addCleanup(self._stop, gate)
        deadline = time.monotonic() + 60
        while not heartbeat.is_file():
            self.assertIsNone(gate.poll(), "the gate ended before its first module ran")
            self.assertLess(time.monotonic(), deadline, "the first module's child never started")
            time.sleep(0.05)
        if mode != "main":
            if sys.platform == "win32":
                os.kill(gate.pid, signal.CTRL_BREAK_EVENT)
            else:
                os.killpg(gate.pid, getattr(signal, mode))
        try:
            gate.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.fail("the gate was still running 30 s after the interrupt")
        self.assertNotEqual(gate.returncode, 0)
        self.assertTrue(_heartbeat_stopped(heartbeat), "the running module's child is still running")
        self.assertEqual((root / "started").read_text(encoding="utf-8").split(), ["tools.test_hold_a"],
                         "the gate started a module after the interrupt")
        self.assertFalse((root / "b-started").exists(), "the second module ran")

    @staticmethod
    def _stop(gate: subprocess.Popen) -> None:
        if gate.poll() is None:
            if sys.platform == "win32":
                subprocess.run(["taskkill", "/PID", str(gate.pid), "/T", "/F"], capture_output=True, check=False)
            else:
                os.killpg(gate.pid, signal.SIGKILL)
            gate.wait()

    def test_ctrl_c_in_the_gate(self) -> None:
        self.interrupt("main")

    @unittest.skipIf(sys.platform == "win32", "POSIX terminal signals")
    def test_sigint_to_the_terminals_process_group(self) -> None:
        self.interrupt("SIGINT")

    @unittest.skipIf(sys.platform == "win32", "POSIX signal")
    def test_sigterm_to_the_gates_process_group(self) -> None:
        self.interrupt("SIGTERM")

    @unittest.skipUnless(sys.platform == "win32", "Windows console control event")
    def test_ctrl_break_to_the_gates_console_group(self) -> None:
        self.interrupt("SIGBREAK")


class TestUnitGateScalesWithSelectedWork(unittest.TestCase):
    """The Python step used to run every selected module in one process under a fixed 1800 s limit.
    A change selecting 31 modules (2121 tests, about 1000 measured hosted seconds, 2728 s on a Windows
    workstation) always hit it, although the same modules passed when run directly.  Each module now
    runs in a process of its own, under a limit scaled to its own measured work that starts with it
    (#3159)."""

    HEAVY = {"test_heavy_a": 385.0, "test_heavy_b": 308.0, "test_mid": 128.0, "test_light_a": 45.0,
             "test_light_b": 30.0, "test_light_c": 30.0}
    SEPARATE = [["test_mutates_a", "test_mutates_b"]]

    def _data(self):
        weights = dict(self.HEAVY, test_mutates_a=2.0, test_mutates_b=3.0)
        return contrib_check.ci_test_shards.parse_weight_data(
            {"default_seconds": 0.5, "weights": weights, "separate": self.SEPARATE})

    def _modules(self, *names: str) -> list[str]:
        return [f"tools.{name}" for name in (names or (*self.HEAVY, "test_mutates_a", "test_mutates_b"))]

    def _limit(self, module: str) -> int:
        weight = self._data().weights[module.rsplit(".", 1)[-1]]
        limit: int = max(contrib_check.UNIT_MIN_TIMEOUT,
                         math.ceil(contrib_check.UNIT_TIMEOUT_PER_MEASURED_SECOND * weight))
        return limit

    def _gate(self, modules: list[str], *, jobs: str = "4", outcome=None):
        calls: list[tuple[tuple[str, ...], int]] = []

        def fake_run(command, **kwargs):
            selected = tuple(arg for arg in command[command.index("unittest") + 1:] if arg != "-v")
            calls.append((selected, kwargs["timeout"]))
            if outcome is not None:
                return outcome(selected, kwargs["timeout"])
            return _Completed(0, "", _PASSED)

        # The gate's process runner, and subprocess.run, which the one-process gate before #3159
        # called, so the failing-before tests below run against that gate unchanged.
        with (
            mock.patch.object(contrib_check.ci_test_shards, "load_weight_data", return_value=self._data()),
            mock.patch.object(contrib_check, "_bounded_process", side_effect=fake_run, create=True),
            mock.patch.object(contrib_check.subprocess, "run", side_effect=fake_run),
            mock.patch.dict(os.environ, {contrib_check.UNIT_JOBS_ENV: jobs}),
            redirect_stdout(io.StringIO()),
        ):
            gate = contrib_check.unit_gate(modules)
        return gate, calls

    def test_heavy_selection_runs_every_module_once_within_its_own_scaled_limit(self) -> None:
        gate, calls = self._gate(self._modules())
        self.assertEqual(gate.status, contrib_check.PASS, gate.detail)
        self.assertCountEqual([selected for selected, _timeout in calls],
                              [(module,) for module in self._modules()])
        for (module,), timeout in calls:
            self.assertEqual(timeout, self._limit(module), module)

    def test_heavy_selection_is_planned_into_parallel_lanes(self) -> None:
        parallel, alone = contrib_check.plan_unit_batches(self._modules(), self._data(), 4)
        self.assertGreater(len(parallel), 1, parallel)
        self.assertEqual(alone[0].modules, ("tools.test_mutates_a", "tools.test_mutates_b"))
        for lane in (*parallel, *alone):
            self.assertEqual(lane.limits, tuple(self._limit(module) for module in lane.modules))

    def test_modules_that_mutate_the_checkout_run_alone_after_the_others(self) -> None:
        _gate, calls = self._gate(self._modules())
        self.assertEqual([selected for selected, _timeout in calls[-2:]],
                         [("tools.test_mutates_a",), ("tools.test_mutates_b",)])
        for selected, _timeout in calls[:-2]:
            self.assertFalse({"tools.test_mutates_a", "tools.test_mutates_b"} & set(selected), calls)

    def test_serial_run_gives_each_module_its_own_scaled_limit(self) -> None:
        heavy = self._modules(*self.HEAVY)
        _gate, calls = self._gate(heavy, jobs="1")
        self.assertEqual(calls, [((module,), self._limit(module)) for module in heavy])

    def test_each_module_gets_its_whole_limit_after_earlier_modules_used_time(self) -> None:
        """#3159: a module's limit starts with it, so the modules before it do not spend it.

        A fake clock advances by each module's run time: 5 s and then 3 s, under a 7 s floor.
        Failing before: one process ran both under one 7 s limit (8 s, so it stopped).  A limit
        counted from the lane's start would leave the second module 2 s and stop it.
        """
        clock = [1000.0]
        durations = {"tools.test_unmeasured_a": 5.0, "tools.test_unmeasured_b": 3.0}

        def outcome(selected, timeout):
            spent = sum(durations[module] for module in selected)
            if spent > timeout:
                clock[0] += timeout
                raise subprocess.TimeoutExpired(cmd="unittest", timeout=timeout)
            clock[0] += spent
            return _Completed(0, "", _PASSED)

        with (
            mock.patch.object(contrib_check, "UNIT_MIN_TIMEOUT", 7),
            mock.patch.object(contrib_check, "time", SimpleNamespace(monotonic=lambda: clock[0])),
        ):
            gate, calls = self._gate(self._modules("test_unmeasured_a", "test_unmeasured_b"), jobs="1",
                                     outcome=outcome)
        self.assertEqual(gate.status, contrib_check.PASS, gate.detail)
        self.assertEqual(calls, [(("tools.test_unmeasured_a",), 7), (("tools.test_unmeasured_b",), 7)])
        self.assertEqual(clock[0], 1008.0)

    def test_a_module_past_its_limit_stops_the_step_starting_more(self) -> None:
        """#3159 review: after one module reaches its limit no further module starts.

        Failing before: every later module still ran under its own limit, so 31 hung modules
        took 31 limits.  The modules not started are named.
        """
        def outcome(selected, _timeout):
            if selected == ("tools.test_light_a",):
                raise subprocess.TimeoutExpired(cmd="unittest", timeout=1800)
            return _Completed(0, "", _PASSED)

        gate, calls = self._gate(self._modules("test_light_a", "test_light_b", "test_light_c"),
                                 jobs="1", outcome=outcome)
        self.assertEqual(gate.status, contrib_check.FAIL)
        self.assertEqual([selected for selected, _timeout in calls], [("tools.test_light_a",)])
        self.assertEqual(gate.detail.splitlines()[-1],
                         "not started after the time limit: tools.test_light_b, tools.test_light_c")

    def test_default_is_two_lanes_with_the_checkout_editors_alone(self) -> None:
        """#3928: with ``CONTRIB_TEST_JOBS`` unset the step runs two parallel lanes, and the modules
        that edit tracked files still run alone after them.  Failing before: the default was one."""
        planned: list[int] = []
        real_plan = contrib_check.plan_unit_batches

        def plan(modules, data, jobs):
            planned.append(jobs)
            return real_plan(modules, data, jobs)

        calls: list[tuple[str, ...]] = []

        def fake_run(command, **_kwargs):
            calls.append(tuple(arg for arg in command[command.index("unittest") + 1:] if arg != "-v"))
            return _Completed(0, "", _PASSED)

        output = io.StringIO()
        with (
            mock.patch.object(contrib_check.ci_test_shards, "load_weight_data", return_value=self._data()),
            mock.patch.object(contrib_check, "plan_unit_batches", side_effect=plan),
            mock.patch.object(contrib_check, "_bounded_process", side_effect=fake_run),
            mock.patch.dict(os.environ),
            redirect_stdout(output),
        ):
            os.environ.pop(contrib_check.UNIT_JOBS_ENV, None)
            self.assertEqual(contrib_check._unit_jobs(), 2)
            gate = contrib_check.unit_gate(self._modules())
        self.assertEqual(gate.status, contrib_check.PASS, gate.detail)
        self.assertEqual(planned, [2])
        self.assertIn("unittest: 2 parallel lane(s), then 2 module(s) alone", output.getvalue())
        self.assertEqual(calls[-2:], [("tools.test_mutates_a",), ("tools.test_mutates_b",)])
        self.assertCountEqual(calls, [(module,) for module in self._modules()])

    def test_small_selection_keeps_the_minimum_limit_for_each_module(self) -> None:
        _gate, calls = self._gate(self._modules("test_unmeasured_a", "test_unmeasured_b"))
        self.assertEqual(calls, [(("tools.test_unmeasured_a",), 1800), (("tools.test_unmeasured_b",), 1800)])

    def test_an_exceeded_limit_is_a_named_failure_naming_its_module(self) -> None:
        def outcome(selected, timeout):
            if "tools.test_heavy_a" in selected:
                raise subprocess.TimeoutExpired(cmd="unittest", timeout=timeout)
            return _Completed(0)

        gate, calls = self._gate(self._modules(), jobs="1", outcome=outcome)
        self.assertEqual(gate.status, contrib_check.FAIL)
        first = gate.detail.splitlines()[0]
        self.assertTrue(first.startswith("UNITTEST_TIME_LIMIT: tools.test_heavy_a (385s of measured work) "
                                         "did not finish within 2310s of its own start"), first)
        self.assertEqual(calls, [(("tools.test_heavy_a",), 2310)])

    def test_a_failing_process_is_named_by_its_modules(self) -> None:
        def outcome(selected, _timeout):
            if "tools.test_heavy_b" in selected:
                return _Completed(1, "", "FAILED (failures=1)")
            return _Completed(0, "", _PASSED)

        gate, _calls = self._gate(self._modules(), outcome=outcome)
        self.assertEqual(gate.status, contrib_check.FAIL)
        self.assertIn("tools.test_heavy_b", gate.detail)
        self.assertIn("FAILED (failures=1)", gate.detail)

    def test_a_skip_in_the_first_lane_does_not_hide_a_failure_in_the_second(self) -> None:
        skipped = _PASSED.replace("... ok", "... skipped 'unavailable'").replace("OK", "OK (skipped=1)")
        failure = "second lane diagnostic\nFAILED (failures=1)"

        def outcome(selected, _timeout):
            if "tools.test_heavy_a" in selected:
                return _Completed(0, "", skipped)
            return _Completed(1, "", failure)

        gate, _calls = self._gate(self._modules("test_heavy_a", "test_heavy_b"), jobs="2", outcome=outcome)
        self.assertEqual(gate.status, contrib_check.FAIL)
        self.assertIn("tools.test_heavy_a", gate.detail)
        self.assertIn("tools.test_heavy_b", gate.detail)
        self.assertIn(failure, gate.output)

    def test_a_bad_job_count_fails_instead_of_guessing(self) -> None:
        for value in ("0", "-2", "many"):
            with self.subTest(value=value):
                gate, calls = self._gate(self._modules(), jobs=value)
                self.assertEqual(gate.status, contrib_check.FAIL)
                self.assertIn(contrib_check.UNIT_JOBS_ENV, gate.detail)
                self.assertEqual(calls, [])

    def test_no_process_gets_less_time_than_its_measured_work_allows(self) -> None:
        """Failing-before on the production path: the heaviest measured modules of the #2981 selection
        ran in one process under 1800 s, about 2.2 times their measured hosted seconds; a
        workstation needed 2.7 times serially and about 4.6 in four parallel processes."""
        import ci_test_shards

        weights = ci_test_shards.load_weight_data().weights
        names = ("test_hle_manifest", "test_dispatch_call_boundary", "test_build_truth",
                 "test_verification_ledger", "test_psp_oracle", "test_native_host_backends")
        calls: list[tuple[tuple[str, ...], int]] = []

        def fake_run(command, **kwargs):
            calls.append((tuple(arg for arg in command[command.index("unittest") + 1:] if arg != "-v"),
                          kwargs["timeout"]))
            return _Completed(0, "", _PASSED)

        with (
            mock.patch.object(contrib_check, "_bounded_process", side_effect=fake_run),
            redirect_stdout(io.StringIO()),
        ):
            gate = contrib_check.unit_gate([f"tools.{name}" for name in names])
        self.assertEqual(gate.status, contrib_check.PASS, gate.detail)
        self.assertCountEqual([module for selected, _t in calls for module in selected],
                              [f"tools.{name}" for name in names])
        for selected, timeout in calls:
            planned = sum(weights[module.rsplit(".", 1)[-1]] for module in selected)
            self.assertGreaterEqual(timeout, 6 * planned, (selected, timeout))

    def test_the_real_weight_data_plans_every_selected_module_once(self) -> None:
        data = contrib_check.ci_test_shards.load_weight_data()
        modules = [f"tools.{name}" for name in contrib_check.ci_test_shards.discover_modules()]
        parallel, alone = contrib_check.plan_unit_batches(modules, data, 4)
        scheduled = [module for unit in (*parallel, *alone) for module in unit.modules]
        self.assertCountEqual(scheduled, modules)
        self.assertEqual(len(parallel), 4)
        separated = {f"tools.{name}" for group in data.separate for name in group}
        self.assertEqual(set(alone[0].modules), separated & set(modules))

    def test_the_native_route_module_has_its_own_floor_above_its_hosted_weight(self) -> None:
        """#3610: ``test_player_package_route`` weighs 2.2 s on hosted runners, where it skips, so it got
        the 1800 s floor, and on a Windows workstation it took 1935 s on its own after #4093 (2449 s
        before).  Failing before: its limit was ``UNIT_MIN_TIMEOUT``.  Another module keeps the
        default floor, and a heavier hosted weight still raises the limit past the module floor."""
        data = contrib_check.ci_test_shards.load_weight_data()
        module = "tools.test_player_package_route"
        self.assertLess(6 * contrib_check._module_weight(module, data), contrib_check.UNIT_MIN_TIMEOUT)
        parallel, alone = contrib_check.plan_unit_batches([module, "tools.test_unmeasured_a"], data, 1)
        limits = {name: limit for unit in (*parallel, *alone)
                  for name, limit in zip(unit.modules, unit.limits, strict=True)}
        self.assertGreater(limits[module], 1935)
        self.assertEqual(limits["tools.test_unmeasured_a"], contrib_check.UNIT_MIN_TIMEOUT)
        self.assertEqual(contrib_check._unit_timeout(2000.0, module), 12000)
        self.assertEqual(contrib_check._unit_timeout(2.0, "tools.test_other"), contrib_check.UNIT_MIN_TIMEOUT)

    def test_a_split_module_weighs_the_sum_of_its_class_weights(self) -> None:
        """#3374 review: ``test_production_smoke`` is listed under ``split`` and has only
        ``MODULE.CLASS`` weights.  Failing before: the gate looked up a module-level weight, found
        none and used the 0.5 s default, so the module's limit fell from 6 times its measured
        seconds to the 1800 s floor, and the lane planner packed it as a 0.5 s module."""
        data = contrib_check.ci_test_shards.parse_weight_data({
            "default_seconds": 0.5, "separate": [], "split": ["test_production_smoke"],
            "weights": {"test_production_smoke.TestA": 300.0, "test_production_smoke.TestB": 200.0},
        })
        measured = 500.0
        self.assertGreater(6 * measured, contrib_check.UNIT_MIN_TIMEOUT)
        module = "tools.test_production_smoke"
        self.assertAlmostEqual(contrib_check._module_weight(module, data), measured, places=2)
        parallel, alone = contrib_check.plan_unit_batches([module], data, 1)
        self.assertEqual(alone, ())
        self.assertGreaterEqual(parallel[0].limits[0], 6 * measured,
                                f"local limit {parallel[0].limits[0]} s for {measured} measured s")
        # Beside two unmeasured modules it is the heavy one and takes a lane of its own.
        light = ["tools.test_unmeasured_a", "tools.test_unmeasured_b"]
        parallel, _alone = contrib_check.plan_unit_batches([module, *light], data, 2)
        self.assertIn((module,), [lane.modules for lane in parallel], parallel)

    def test_every_split_module_has_class_weights(self) -> None:
        """A split module has no module-level weight, so with no ``MODULE.CLASS`` weight either the
        gate would give it the default seconds and the floor limit, whatever it costs (#3374)."""
        data = contrib_check.ci_test_shards.load_weight_data()
        for name in data.split:
            with self.subTest(module=name):
                self.assertNotIn(name, data.weights)
                classes = [unit for unit in data.weights
                           if unit != name and contrib_check.ci_test_shards.unit_module(unit) == name]
                self.assertTrue(classes, f"{name} is listed under split but has no MODULE.CLASS weight")


class TestStrictCompileIncludePath(unittest.TestCase):
    """A `tests/native` unit may include a `src/player` header by bare name.

    Those units sit outside `src/`, so the include resolves only when the
    strict-compile line carries `-Isrc/player`.  The flag was missing, so five
    tracked test units the change never touched failed the gate with a bare
    `fatal error: <player header>: No such file or directory`.
    """

    def _player_headers(self) -> set[str]:
        return {path.name for path in (ROOT / "src" / "player").glob("*.h")}

    def _unit_player_includes(self, relative: str) -> list[str]:
        """The `src/player` headers a `tests/native` unit includes by bare name."""
        source = (ROOT / relative).read_text(encoding="utf-8", errors="replace")
        names = {
            Path(name).name
            for name in re.findall(r'#\s*include\s+"([^"]+)"', source)
        }
        return sorted(names & self._player_headers())

    def _player_including_tests(self) -> list[str]:
        found: list[str] = []
        for path in sorted((ROOT / "tests" / "native").glob("*.c")):
            relative = path.relative_to(ROOT).as_posix()
            if self._unit_player_includes(relative):
                found.append(relative)
        return found

    def _needs_installed_sdk(self, relative: str) -> bool:
        """Does one of the unit's player headers pull a header outside the project?

        A slash inside an angle include means an SDK header (`<SDL3/SDL.h>`), and
        standard C headers never carry one.  `ui_clip.h` and `player_host.h`
        pull SDL3, which the native and UI gates build and the Python-only shard
        that runs this file does not install.
        """
        for name in self._unit_player_includes(relative):
            header = (ROOT / "src" / "player" / name).read_text(encoding="utf-8")
            if re.search(r'#\s*include\s+<[^>]*/[^>]*>', header):
                return True
        return False

    def test_the_player_include_path_is_on_the_strict_compile_line(self) -> None:
        self.assertIn("-Isrc/player", contrib_check.STRICT_C_FLAGS)

    def test_every_unit_including_a_player_header_compiles(self) -> None:
        files = self._player_including_tests()
        self.assertTrue(
            files,
            "no tests/native unit includes a src/player header any more; "
            "retire this regression together with the last such unit",
        )
        for relative in files:
            with self.subTest(unit=relative):
                gate = contrib_check.c_gate([relative])
                if gate.status == contrib_check.SKIP:
                    self.skipTest(gate.detail)
                if gate.status == contrib_check.PASS:
                    continue
                # This regression owns the include path, not every dependency of
                # every unit.  A unit whose player header pulls an SDK header can
                # only reach a full compile where that SDK is installed, so on a
                # runner that installs none the SDK header may be what is
                # missing - a *player* header may not, which is the claim here.
                self.assertTrue(self._needs_installed_sdk(relative), gate.detail)
                for name in self._unit_player_includes(relative):
                    self.assertNotIn(f"{name}: No such file or directory",
                                     gate.detail)


def _makefile_text() -> str:
    """The Makefile and the fragments it includes, continuation lines joined."""
    parts = [read_makefile(ROOT)]
    parts.extend(path.read_text(encoding="utf-8") for path in sorted((ROOT / "mk").glob("*.mk")))
    return re.sub(r"\\\n[ \t]*", " ", "\n".join(parts))


def _assignments(text: str) -> dict[str, list[str]]:
    """Every value assigned to each variable, across all conditional branches.

    The drift checks ask whether a flag is on a recipe at all, so the union of
    the alternatives is the right reading: a flag present in any branch counts.
    """
    found: dict[str, list[str]] = {}
    pattern = re.compile(r"^(?:override\s+)?([A-Za-z0-9_.-]+)\s*(?::=|\?=|\+=|=)\s*(.*)$", re.M)
    for name, value in pattern.findall(text):
        values = found.setdefault(name, [])
        # The same value assigned twice is one alternative; joining both copies
        # would split a flag such as -I$(DIR)/include into "-Idir dir/include".
        if value not in values:
            values.append(value)
    # A `define NAME ... endef` block is a variable too; a recipe uses it as
    # `$(call NAME)` (the achievements selftest's command, for one).
    for name, body in re.findall(r"^define\s+([A-Za-z0-9_.-]+)[ \t]*\n(.*?)^endef\b", text, re.M | re.S):
        values = found.setdefault(name, [])
        if body not in values:
            values.append(body)
    return found


_CONDITIONAL_OPEN = re.compile(r"^\s*(?:ifeq|ifneq|ifdef|ifndef)\b")
_CONDITIONAL_CLOSE = re.compile(r"^\s*endif\b")
_DEFINE_OPEN = re.compile(r"^\s*(?:override\s+)?define\b")
_DEFINE_CLOSE = re.compile(r"^\s*endef\b")


def _default_assignments(text: str) -> dict[str, list[str]]:
    """The values assigned outside every conditional: the default build.

    Unlike `_assignments`, an append inside an ``ifeq``/``ifdef`` branch (an
    opt-in debug or trace switch, a platform's SDK folder) is left out, so a
    rule expanded with this map carries exactly the flags every default build
    passes, and in the order it passes them.
    """
    found: dict[str, list[str]] = {}
    pattern = re.compile(r"^(?:override\s+)?([A-Za-z0-9_.-]+)\s*(?::=|\?=|\+=|=)\s*(.*)$")
    depth = 0
    in_define = False
    for line in text.splitlines():
        if in_define:
            in_define = _DEFINE_CLOSE.match(line) is None
            continue
        if _DEFINE_OPEN.match(line):
            in_define = True
        elif _CONDITIONAL_OPEN.match(line):
            depth += 1
        elif _CONDITIONAL_CLOSE.match(line):
            depth -= 1
        elif depth == 0 and (match := pattern.match(line)) is not None:
            values = found.setdefault(match.group(1), [])
            if match.group(2) not in values:
                values.append(match.group(2))
    return found


def _expand(text: str, assignments: dict[str, list[str]], depth: int = 0) -> str:
    if depth > 10:
        return text
    return re.sub(
        r"\$\((?:call\s+)?([A-Za-z0-9_.-]+)\)",
        lambda match: _expand(" ".join(assignments.get(match.group(1), [])), assignments, depth + 1),
        text,
    )


def _rule_blocks(text: str, target: str) -> list[str]:
    """Header plus recipe of every rule whose target is exactly *target*."""
    lines = text.splitlines()
    blocks: list[str] = []
    for index, line in enumerate(lines):
        if not line.startswith(target + ":") or line.startswith(target + ":="):
            continue
        recipe = [line]
        for following in lines[index + 1:]:
            if not following.startswith("\t"):
                break
            recipe.append(following)
        blocks.append("\n".join(recipe))
    return blocks


def _has_flag(text: str, flag: str) -> bool:
    return re.search(re.escape(flag) + r"(?![A-Za-z0-9_./-])", text) is not None


def _python_builder_info(
    module_path: str, func_name: str,
) -> tuple[set[str], set[str], set[str], set[str]]:
    """Return ``(sources, defines, includes, warnings)`` from a Python build helper."""
    path = ROOT / module_path
    tree = ast.parse(path.read_text(encoding="utf-8"), filename=module_path)
    func = next(
        (node for node in ast.walk(tree)
         if isinstance(node, ast.FunctionDef) and node.name == func_name),
        None,
    )
    if func is None:
        raise AssertionError(f"no function `{func_name}` in {module_path}")

    sources: set[str] = set()
    defines: set[str] = set()
    includes: set[str] = set()
    warnings: set[str] = set()
    for node in ast.walk(func):
        if isinstance(node, ast.Constant) and isinstance(node.value, str):
            text = node.value
            if text.startswith("-D") and len(text) > 2:
                defines.add(text[2:])
            elif text.startswith("-I") and len(text) > 2:
                includes.add(text[2:])
            elif text.startswith("-Wno-"):
                warnings.add(text)
            elif text.endswith(".c"):
                sources.add(text)
        elif isinstance(node, ast.BinOp) and isinstance(node.op, ast.Div):
            parts: list[str] = []
            cur: ast.AST = node
            while isinstance(cur, ast.BinOp) and isinstance(cur.op, ast.Div):
                if isinstance(cur.right, ast.Constant) and isinstance(cur.right.value, str):
                    parts.append(cur.right.value)
                    cur = cur.left
                else:
                    parts = []
                    break
            if parts and isinstance(cur, ast.Name) and cur.id == "ROOT":
                sources.add("/".join(reversed(parts)))
    return sources, defines, includes, warnings


class TestStrictCompileFlagsMirrorTheMakefile(unittest.TestCase):
    """Each source is compiled with the flags the build compiles it with.

    The gate compiled every changed source with one fixed line, so a selftest
    whose hooks are declared under its own define (`SR_HLE_THREAD_SELFTEST`,
    `SR_SCHED_LIVENESS_TEST`), a player screen that includes `nk_ui.h`, and the
    Vulkan backend all failed on unchanged `origin/main`, for every contributor
    who touched them.  The per-source table must stay the build's own flags.
    """
    assignments: dict[str, list[str]]
    makefile: str

    @classmethod
    def setUpClass(cls) -> None:
        cls.makefile = _makefile_text()
        cls.assignments = _assignments(cls.makefile)

    def _assert_unit_matches_build(self, source: str, unit: contrib_check.StrictUnit) -> None:
        self.assertTrue((ROOT / source).is_file(), f"{source} is not in the tree")
        self.assertTrue(
            bool(unit.recipes) != bool(unit.builder),
            f"{source} must name either Makefile recipes or a Python builder, not neither or both",
        )
        if unit.builder is not None:
            module_path, func_name = unit.builder
            self.assertTrue((ROOT / module_path).is_file(), f"{module_path} is not in the tree")
            sources, defines, includes, warnings = _python_builder_info(module_path, func_name)
            self.assertIn(
                source, sources,
                f"{module_path}:{func_name} does not compile {source}; the table names the wrong builder",
            )
            self.assertEqual(
                set(unit.defines), defines,
                f"defines for {source} ({sorted(unit.defines)}) differ from "
                f"{module_path}:{func_name} ({sorted(defines)})",
            )
            for include in unit.includes:
                self.assertIn(
                    include, includes,
                    f"-I{include} is listed for {source} but is not on {module_path}:{func_name}",
                )
            covered_includes = set(contrib_check.STRICT_C_FLAGS) | {f"-I{inc}" for inc in unit.includes}
            for include in sorted(includes):
                self.assertIn(
                    f"-I{include}", covered_includes,
                    f"{module_path}:{func_name} passes -I{include} for {source}, "
                    "which is missing from STRICT_C_FLAGS and STRICT_C_UNITS",
                )
            for warning in unit.warnings:
                self.assertIn(
                    warning, warnings,
                    f"{warning} is listed for {source} but is not on {module_path}:{func_name}",
                )
            self.assertFalse(
                unit.generated,
                f"{source} uses a Python builder and cannot name Makefile generated headers",
            )
            self.assertFalse(unit.leading_includes, f"{source} uses a Python builder and cannot order Makefile includes")
            return

        building: list[str] = []
        raw: list[str] = []
        for target in unit.recipes:
            blocks = _rule_blocks(self.makefile, target)
            self.assertTrue(blocks, f"no Makefile rule `{target}:` (named for {source})")
            for block in blocks:
                expanded = _expand(block, self.assignments)
                if source in expanded:
                    building.append(expanded)
                    raw.append(block)
        self.assertTrue(
            building, f"none of {unit.recipes} compiles {source}; the table names the wrong rule",
        )
        recipe = "\n".join(building)
        for define in unit.defines:
            self.assertTrue(
                _has_flag(recipe, f"-D{define}"),
                f"-D{define} is listed for {source} but is not on {unit.recipes}",
            )
        for include in unit.includes:
            self.assertTrue(
                _has_flag(recipe, f"-I{include}"),
                f"-I{include} is listed for {source} but is not on {unit.recipes}",
            )
        for warning in unit.warnings:
            self.assertTrue(
                _has_flag(recipe, warning),
                f"{warning} is listed for {source} but is not on {unit.recipes}",
            )
        for include in unit.leading_includes:
            flag = f"-I{include}"
            commands = [_expand(" ".join(block.splitlines()[1:]), self.assignments).split() for block in raw]
            self.assertTrue(any(flag in tokens for tokens in commands),
                            f"{flag} is listed first for {source} but is not on {unit.recipes}")
            for tokens in commands:
                if flag in tokens and "-Isrc/rt" in tokens:
                    self.assertLess(tokens.index(flag), tokens.index("-Isrc/rt"),
                                    f"{flag} is listed first for {source} but {unit.recipes} passes it after -Isrc/rt")
        for header in unit.generated:
            self.assertTrue(
                any(header.include in block for block in raw),
                f"{header.include} ({header.name}) is not on {unit.recipes}",
            )

    def test_every_listed_flag_is_on_the_recipe_that_builds_the_source(self) -> None:
        for source, unit in contrib_check.STRICT_C_UNITS.items():
            with self.subTest(source=source):
                self._assert_unit_matches_build(source, unit)

    def test_every_common_include_directory_is_one_the_makefile_uses(self) -> None:
        for flag in contrib_check.STRICT_C_FLAGS:
            if not flag.startswith("-I"):
                continue
            with self.subTest(flag=flag):
                self.assertTrue((ROOT / flag[2:]).is_dir(), f"{flag} names no directory")
                self.assertTrue(_has_flag(self.makefile, flag), f"the Makefile never passes {flag}")

    def test_the_drift_check_catches_a_define_the_recipe_does_not_set(self) -> None:
        """Guard the guard: an invented define must not be found on the recipe."""
        blocks = _rule_blocks(self.makefile, "sched-selftest-one")
        recipe = "\n".join(_expand(block, self.assignments) for block in blocks)
        self.assertTrue(_has_flag(recipe, "-DSR_SCHED_LIVENESS_TEST"))
        self.assertFalse(_has_flag(recipe, "-DSR_SCHED_LIVENESS"))
        self.assertFalse(_has_flag(recipe, "-DSR_HLE_THREAD_SELFTEST"))

    def test_the_drift_check_catches_a_python_builder_define_mismatch(self) -> None:
        """Guard the guard: missing or extra defines on a Python-built unit fail."""
        missing = contrib_check.StrictUnit(
            builder=("tools/nk_cli.py", "_build_vram_decoder"),
            defines=(),
        )
        with self.assertRaises(AssertionError):
            self._assert_unit_matches_build("src/rt/ge_vram_cli.c", missing)

        wrong = contrib_check.StrictUnit(
            builder=("tools/nk_cli.py", "_build_vram_decoder"),
            defines=("SR_GE_VRAM_DECODER_CLI", "SR_NOT_IN_BUILDER"),
        )
        with self.assertRaises(AssertionError):
            self._assert_unit_matches_build("src/rt/ge_vram_cli.c", wrong)

    def test_sources_that_include_vendored_headers_compile_clean(self) -> None:
        """The achievements and CHD sources find their vendored headers.

        Failing before: strict-c-compile reported ``rc_client.h`` and
        ``libchdr/chd.h`` as missing for any change to these files, a FAIL the
        build never sees.
        """
        compiler = contrib_check.find_tool("gcc") or contrib_check.find_tool("cc")
        if compiler is None:
            self.skipTest("no C compiler on PATH")
        for source in ("src/core/nk_achievements.c", "src/core/nk_disc_chd.c",
                       "tests/native/test_disc_expand.c"):
            with self.subTest(source=source):
                command, reason = contrib_check.strict_compile_command(compiler, source, [])
                self.assertEqual(reason, "")
                assert command is not None
                result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=600)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_a_leading_include_comes_before_the_common_folders(self) -> None:
        """Failing before: nk_h264_api.c failed strict-c-compile on unchanged main.

        Its rule puts `-Isrc/rt/h264_ffmpeg_sub` before `$(CFLAGS)`, so the subset's
        `config.h` is found first. The table could only append include folders, so the
        strict line found another header first and the compile stopped.
        """
        source = "src/rt/h264_ffmpeg_sub/nk_h264_api.c"
        command, reason = contrib_check.strict_compile_command("cc", source, [])
        self.assertEqual(reason, "")
        assert command is not None
        self.assertLess(command.index("-Isrc/rt/h264_ffmpeg_sub"), command.index("-Isrc/rt"))
        self.assertIn("-Werror", command)
        self.assertEqual(command[-1], source)

    def test_the_drift_check_catches_a_leading_include_the_recipe_does_not_pass(self) -> None:
        """Guard the guard: a first folder the rule does not pass must fail."""
        unit = contrib_check.STRICT_C_UNITS["src/rt/h264_ffmpeg_sub/nk_h264_api.c"]
        wrong = contrib_check.StrictUnit(recipes=unit.recipes, defines=unit.defines,
                                         leading_includes=("src/rt/h264_ffmpeg_sub/libavcodec",))
        with self.assertRaises(AssertionError):
            self._assert_unit_matches_build("src/rt/h264_ffmpeg_sub/nk_h264_api.c", wrong)

    def test_a_selftest_is_compiled_with_its_own_defines(self) -> None:
        command, reason = contrib_check.strict_compile_command("cc", "tests/native/hle_thread_selftest.c", [])
        self.assertEqual(reason, "")
        for define in ("SR_HLE_THREAD_SELFTEST", "SR_CORO_LIFECYCLE_TEST", "SR_SCHED_LIVENESS_TEST"):
            self.assertIn(f"-D{define}", command)
        self.assertEqual(command[-1], "tests/native/hle_thread_selftest.c")
        plain, _ = contrib_check.strict_compile_command("cc", "src/rt/hle.c", [])
        self.assertFalse([flag for flag in plain if flag.startswith("-D")])

    def test_achievements_bridge_uses_player_rcheevos_include_paths(self) -> None:
        source = "src/core/nk_achievements.c"
        command, reason = contrib_check.strict_compile_command("cc", source, [])
        self.assertEqual(reason, "")
        self.assertIn("-Ithird_party/rcheevos/include", command)
        self.assertIn("-Ithird_party/rcheevos/src", command)

        unit = contrib_check.STRICT_C_UNITS[source]
        self.assertEqual(unit.recipes, ("$(PLAYER_EXE)",))
        recipe = " ".join(
            _expand(block, self.assignments)
            for block in _rule_blocks(self.makefile, "$(PLAYER_EXE)")
        )
        self.assertIn(source, recipe)
        self.assertTrue(_has_flag(recipe, "-Ithird_party/rcheevos/include"))
        self.assertTrue(_has_flag(recipe, "-Ithird_party/rcheevos/src"))


#: Flags that set a compile's language standard or warning policy.
_POLICY_FLAG = re.compile(r"^(?:-std=\S+|-w|-W(?!l,|a,|p,)\S+|-pedantic\S*)$")


class TestVendoredFilesUseTheirBuildFlags(unittest.TestCase):
    """Imported upstream code is compiled with the flags its own build uses.

    Failing before: any change to `src/rt/atrac3p/libavcodec/atrac3.c` (an
    imported FFmpeg file) failed strict-c-compile on upstream `sign-compare` and
    `pointer-sign` warnings under `-std=c11 -Werror`, flags the build never
    compiles that file with.
    """

    makefile: str
    assignments: dict[str, list[str]]
    default_build: dict[str, list[str]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.makefile = _makefile_text()
        cls.assignments = _assignments(cls.makefile)
        cls.default_build = _default_assignments(cls.makefile)

    def test_only_manifest_imports_take_the_vendored_flags(self) -> None:
        for source in ("src/rt/atrac3p/libavcodec/atrac3.c",           # imported + LOCAL DELTA
                       "src/rt/atrac3p/libavcodec/atrac3plusdsp.c",     # imported byte-identical
                       "src/rt/h264_ffmpeg_sub/libavcodec/h264_slice.c",
                       "third_party/libchdr/src/libchdr_chd.c",
                       "third_party/libchdr/deps/zstd-1.5.7/zstddeclib.c"):
            with self.subTest(source=source):
                self.assertIsNotNone(contrib_check.vendored_build(source))
        for source in ("src/rt/atrac3p/atrac3p_api.c",                 # AUTHORED stand-in
                       "src/rt/h264_ffmpeg_sub/nk_h264_api.c",          # AUTHORED API layer
                       "src/rt/atrac3p/libavcodec/not_in_manifest.c",
                       "src/rt/hle.c"):
            with self.subTest(source=source):
                self.assertIsNone(contrib_check.vendored_build(source))

    def test_project_files_keep_the_strict_line(self) -> None:
        strict, _ = contrib_check.strict_compile_command("cc", "src/rt/atrac3p/atrac3p_api.c", [])
        assert strict is not None
        self.assertIn("-Werror", strict)
        vendored, reason = contrib_check.strict_compile_command("cc", "src/rt/atrac3p/libavcodec/atrac3.c", [])
        self.assertEqual(reason, "")
        assert vendored is not None
        self.assertNotIn("-Werror", vendored)
        self.assertIn("-fsyntax-only", vendored)
        self.assertEqual(vendored[-1], "src/rt/atrac3p/libavcodec/atrac3.c")

    def test_vendored_flags_mirror_the_makefile_rules(self) -> None:
        for folder, build in contrib_check.VENDORED_BUILDS.items():
            with self.subTest(folder=folder):
                self.assertTrue((ROOT / folder / "PROVENANCE.md").is_file(), folder)
                blocks = [block for target in build.recipes for block in _rule_blocks(self.makefile, target)]
                blocks = [block for block in blocks
                          if _expand(block.splitlines()[0], self.assignments).split(":", 1)[1].strip()
                          .startswith(folder)]
                self.assertTrue(blocks, f"no rule in {build.recipes} compiles sources under {folder}")
                for block in blocks:
                    # The command lines only: the rule's header expands its prerequisites too.
                    recipe = _expand(" ".join(block.splitlines()[1:]), self.assignments)
                    flags = list(build.flags)
                    while flags:
                        flag = flags.pop(0)
                        if flag == "-include":
                            flag = f"-include {flags.pop(0)}"
                            self.assertIn(flag, recipe, f"{flag} is listed for {folder} but not on its rule")
                            continue
                        self.assertTrue(_has_flag(recipe, flag),
                                        f"{flag} is listed for {folder} but not on its rule")
                    on_rule = {token for token in recipe.split() if _POLICY_FLAG.match(token)}
                    listed = {flag for flag in build.flags if _POLICY_FLAG.match(flag)}
                    self.assertEqual(listed, on_rule,
                                     f"{folder}: the standard and warning flags differ from its rule")
                    # Defines and include folders, both ways, against the default build's
                    # expansion; the include folders also in order, since the compiler
                    # searches them left to right.
                    default = _expand(" ".join(block.splitlines()[1:]), self.default_build).split()
                    self.assertEqual({flag for flag in build.flags if flag.startswith(("-D", "-U"))},
                                     {token for token in default if token.startswith(("-D", "-U"))},
                                     f"{folder}: the defines differ from its rule")
                    self.assertEqual(list(dict.fromkeys(flag for flag in build.flags if flag.startswith("-I"))),
                                     list(dict.fromkeys(token for token in default if token.startswith("-I"))),
                                     f"{folder}: the include folders or their order differ from its rule")

    def test_the_policy_check_catches_an_added_werror(self) -> None:
        """Guard the guard: listing -Werror for a set its rule builds without it must fail."""
        build = contrib_check.VENDORED_BUILDS["src/rt/atrac3p/"]
        stricter = contrib_check.VendoredBuild(build.recipes, build.flags + ("-Werror",))
        with mock.patch.dict(contrib_check.VENDORED_BUILDS, {"src/rt/atrac3p/": stricter}):
            result = unittest.TestResult()
            TestVendoredFilesUseTheirBuildFlags("test_vendored_flags_mirror_the_makefile_rules").run(result)
        self.assertTrue(result.failures, "an invented -Werror was not caught")

    def _mirror_check_fails(self, folder: str, flags: tuple[str, ...]) -> bool:
        build = contrib_check.VendoredBuild(contrib_check.VENDORED_BUILDS[folder].recipes, flags)
        with mock.patch.dict(contrib_check.VENDORED_BUILDS, {folder: build}):
            result = unittest.TestResult()
            TestVendoredFilesUseTheirBuildFlags("test_vendored_flags_mirror_the_makefile_rules").run(result)
        return bool(result.failures)

    def test_the_mirror_check_catches_define_and_include_drift(self) -> None:
        """Guard the guard, both ways: a define or folder dropped, invented or reordered must fail."""
        libchdr = contrib_check.VENDORED_BUILDS["third_party/libchdr/"].flags
        h264 = contrib_check.VENDORED_BUILDS["src/rt/h264_ffmpeg_sub/"].flags
        local = h264.index("-Isrc/rt/h264_ffmpeg_sub")
        mutants = {
            "a define dropped": ("third_party/libchdr/",
                                 tuple(flag for flag in libchdr if flag != "-DMINIZ_NO_TIME")),
            "an include dropped": ("third_party/libchdr/",
                                   tuple(flag for flag in libchdr if flag != "-Ithird_party/libchdr/deps/miniz-3.1.2")),
            "a define invented": ("third_party/libchdr/", libchdr + ("-DMINIZ_NO_MALLOC",)),
            "an include invented": ("third_party/libchdr/", libchdr + ("-Ithird_party/libchdr/src",)),
            "includes reordered": ("src/rt/h264_ffmpeg_sub/",
                                   h264[:local] + h264[local + 1:] + (h264[local],)),
        }
        for name, (folder, flags) in mutants.items():
            with self.subTest(mutant=name):
                self.assertTrue(self._mirror_check_fails(folder, flags), f"{name} was not caught")

    def test_the_default_build_leaves_out_conditional_appends(self) -> None:
        text = ("X ?= -DA\nifeq ($(OPT),1)\nX += -DB\nelse\nX += -DC\nendif\n"
                "define RULE\nX += -DD\nendef\nX += -DE\n")
        self.assertEqual(_default_assignments(text), {"X": ["-DA", "-DE"]})
        self.assertEqual(_assignments(text)["X"], ["-DA", "-DB", "-DC", "-DD", "-DE"])

    def test_an_imported_file_compiles_with_its_build_flags(self) -> None:
        compiler = contrib_check.os.environ.get("CC") or contrib_check.find_tool("gcc") or contrib_check.find_tool("cc")
        if compiler is None:
            self.skipTest("no C compiler on PATH")
        for source in ("src/rt/atrac3p/libavcodec/atrac3.c",
                       "src/rt/h264_ffmpeg_sub/libavcodec/h264_slice.c",
                       "third_party/libchdr/src/libchdr_flac.c"):
            with self.subTest(source=source):
                gate = contrib_check.c_gate([source])
                self.assertEqual(gate.status, contrib_check.PASS, gate.detail)


class TestStrictCompileUnavailableInputs(unittest.TestCase):
    def _fail_if_compiled(self, *args, **kwargs):
        raise AssertionError("the compiler must not run for a file that cannot be compiled here")

    def test_a_missing_generated_header_is_not_run_rather_than_failed(self) -> None:
        with tempfile.TemporaryDirectory() as empty, \
                mock.patch.dict(contrib_check.os.environ, {"BUILD_ROOT": empty, "CC": "cc"}), \
                mock.patch.object(contrib_check, "vulkan_include_flags", return_value=([], "")), \
                mock.patch.object(contrib_check.subprocess, "run", side_effect=self._fail_if_compiled):
            gate = contrib_check.c_gate(["tests/fixtures/cosim/cosim_selftest.c"])
        self.assertEqual(gate.status, contrib_check.NOT_RUN)
        self.assertIn("cosim_recomp_funcs.h", gate.detail)
        self.assertIn("make cosim-selftest", gate.detail)

    def test_a_present_generated_header_is_put_on_the_include_path(self) -> None:
        with tempfile.TemporaryDirectory() as root:
            fixture = Path(root) / "cosim" / "fixture"
            fixture.mkdir(parents=True)
            (Path(root) / "cosim" / "cosim_recomp_funcs.h").write_text("", encoding="ascii")
            for name in ("cosim_cells.h", "cosim_fpu_corpus.h"):
                (fixture / name).write_text("", encoding="ascii")
            with mock.patch.dict(contrib_check.os.environ, {"BUILD_ROOT": root}):
                command, reason = contrib_check.strict_compile_command(
                    "cc", "tests/fixtures/cosim/cosim_selftest.c", [],
                )
        self.assertEqual(reason, "")
        self.assertIn(f"-I{root}/cosim", command)
        self.assertIn(f"-I{root}/cosim/fixture", command)
        self.assertEqual(command.count(f"-I{root}/cosim/fixture"), 1)
        self.assertIn("-DSR_INSTRUCTION_TRACE", command)

    def test_a_missing_vulkan_sdk_is_a_skip_with_its_reason_never_a_pass(self) -> None:
        missing = _Completed(
            1, "", "src/rt/gpu_sdl3vk/ge_gpu.c:82:10: fatal error: vulkan/vulkan.h: "
            "No such file or directory\ncompilation terminated.",
        )
        with mock.patch.dict(contrib_check.os.environ, {"CC": "cc"}), \
                mock.patch.object(contrib_check, "discover_vulkan_sdk",
                                  side_effect=contrib_check.VulkanSdkError("No usable Vulkan SDK found.")), \
                mock.patch.object(contrib_check.subprocess, "run", return_value=missing):
            gate = contrib_check.c_gate(["src/rt/gpu_sdl3vk/ge_gpu.c"])
        self.assertEqual(gate.status, contrib_check.SKIP)
        self.assertIn("Vulkan SDK", gate.detail)
        self.assertIn("No usable Vulkan SDK found.", gate.detail)

    def _gate_for_output(self, source: str, stderr: str):
        with mock.patch.dict(contrib_check.os.environ, {"CC": "cc"}), \
                mock.patch.object(contrib_check, "vulkan_include_flags", return_value=([], "")), \
                mock.patch.object(contrib_check.subprocess, "run", return_value=_Completed(1, "", stderr)):
            return contrib_check.c_gate([source])

    def test_a_missing_pspsdk_header_is_a_skip_with_its_reason_never_a_fail(self) -> None:
        for header in ("pspkernel.h", "pspiofilemgr_fcntl.h", "psputility_osk.h"):
            with self.subTest(header=header):
                gate = self._gate_for_output(
                    "tests/fixtures/psp_oracle/probe_ge_sample.c",
                    f"tests/fixtures/psp_oracle/probe_ge_sample.c:5:10: fatal error: {header}: "
                    "No such file or directory\ncompilation terminated.",
                )
                self.assertEqual(gate.status, contrib_check.SKIP)
                self.assertIn("PSPSDK", gate.detail)
                self.assertIn(header, gate.detail)

    def test_only_the_sdl_2_header_of_a_psp_program_is_a_skip(self) -> None:
        source = "tests/fixtures/homebrew_corpus/sdl-rect/main.c"
        for header, status in (("SDL.h", contrib_check.SKIP), ("SDL.hpp", contrib_check.FAIL),
                               ("SDL_rect.h", contrib_check.FAIL), ("sdl.h", contrib_check.FAIL)):
            with self.subTest(header=header):
                gate = self._gate_for_output(source, f"{source}:8:10: fatal error: {header}: "
                                                     "No such file or directory\ncompilation terminated.")
                self.assertEqual(gate.status, status)
                self.assertIn(header, gate.detail)

    def test_a_missing_project_psp_header_still_fails(self) -> None:
        gate = self._gate_for_output(
            "tests/native/test_player_state.c",
            "tests/native/test_player_state.c:3:10: fatal error: psp_seal_fixture.h: "
            "No such file or directory\ncompilation terminated.",
        )
        self.assertEqual(gate.status, contrib_check.FAIL)

    def test_a_missing_libctru_header_is_a_skip_with_its_reason_never_a_fail(self) -> None:
        for header in ("3ds.h", "3ds/types.h", "3ds/services/hid.h"):
            with self.subTest(header=header):
                gate = self._gate_for_output(
                    "src/platform/n3ds/lite_present.c",
                    f"src/platform/n3ds/lite_present.c:3:10: fatal error: {header}: "
                    "No such file or directory\ncompilation terminated.",
                )
                self.assertEqual(gate.status, contrib_check.SKIP)
                self.assertIn("libctru", gate.detail)
                self.assertIn(header, gate.detail)

    def test_a_missing_project_header_named_like_libctru_still_fails(self) -> None:
        for header in ("3ds_frame.h", "3dsx.h", "n3ds.h", "lite_3ds.h", "3ds.hpp", "3ds/Types.h"):
            with self.subTest(header=header):
                gate = self._gate_for_output(
                    "src/platform/n3ds/lite_present.c",
                    f"src/platform/n3ds/lite_present.c:3:10: fatal error: {header}: "
                    "No such file or directory\ncompilation terminated.",
                )
                self.assertEqual(gate.status, contrib_check.FAIL)

    def test_a_header_beside_a_compiled_source_is_named(self) -> None:
        """A pass over the changed sources does not cover a changed header none of them includes."""
        source, header = "src/core/nk_achievements.c", "src/core/nk_achievements.h"
        self.assertTrue((ROOT / source).is_file() and (ROOT / header).is_file())
        with mock.patch.object(contrib_check, "find_tool", return_value="gcc"), \
                mock.patch.object(contrib_check, "strict_compile_command", return_value=(["gcc"], "")), \
                mock.patch.object(contrib_check, "_run", return_value=contrib_check.Gate("cc", contrib_check.PASS)):
            both, alone = contrib_check.c_gate([source, header]), contrib_check.c_gate([source])
        self.assertEqual((both.status, alone.status), (contrib_check.PASS, contrib_check.PASS))
        self.assertIn(header, both.detail)
        self.assertEqual(alone.detail, "1 file(s)")

    def test_a_real_error_beside_a_missing_sdk_header_still_fails(self) -> None:
        for header in ("pspkernel.h", "vulkan/vulkan.h", "3ds.h"):
            with self.subTest(header=header):
                gate = self._gate_for_output(
                    "tests/fixtures/psp_oracle/probe_ge_sample.c",
                    "tests/fixtures/psp_oracle/probe_ge_sample.c:2:1: error: unknown type name 'foo_t'\n"
                    f"tests/fixtures/psp_oracle/probe_ge_sample.c:5:10: fatal error: {header}: "
                    "No such file or directory\ncompilation terminated.",
                )
                self.assertEqual(gate.status, contrib_check.FAIL)
                self.assertIn("unknown type name", gate.detail)

    def test_a_real_error_far_above_a_missing_sdk_header_still_fails(self) -> None:
        """Failing-before: the SDK classification read only the six lines shown in the detail, so an error with
        its source and caret lines above the missing header's block was classified as a missing SDK (SKIP)."""
        source = "tests/fixtures/psp_oracle/probe_ge_sample.c"
        gate = self._gate_for_output(
            source,
            "In file included from tests/fixtures/psp_oracle/probe_ge_sample.c:1:\n"
            "tests/fixtures/psp_oracle/h.h:1:1: error: unknown type name 'foo_t'\n"
            "    1 | foo_t x;\n"
            "      | ^~~~~\n"
            f"{source}:2:10: fatal error: vulkan/vulkan.h: No such file or directory\n"
            "    2 | #include <vulkan/vulkan.h>\n"
            "      |          ^~~~~~~~~~~~~~~~~\n"
            "compilation terminated.",
        )
        self.assertEqual(gate.status, contrib_check.FAIL, gate.detail)

    def test_a_discovered_vulkan_sdk_is_on_the_include_path(self) -> None:
        sdk = Path(tempfile.gettempdir()) / "VulkanSDK" / "1.4.0"
        with mock.patch.object(contrib_check, "discover_vulkan_sdk", return_value=sdk):
            flags, reason = contrib_check.vulkan_include_flags()
        self.assertEqual(reason, "")
        self.assertIn(f"-I{sdk.as_posix()}/include", flags)

    def test_a_real_failure_outranks_a_skip_and_a_not_run(self) -> None:
        def fake_run(command, **kwargs):
            if command[-1].endswith("ge_gpu.c"):
                return _Completed(1, "", "fatal error: vulkan/vulkan.h: No such file or directory")
            return _Completed(1, "", "src/rt/hle.c:1:1: error: boom")

        with tempfile.TemporaryDirectory() as empty, \
                mock.patch.dict(contrib_check.os.environ, {"BUILD_ROOT": empty, "CC": "cc"}), \
                mock.patch.object(contrib_check, "vulkan_include_flags", return_value=([], "none")), \
                mock.patch.object(contrib_check.subprocess, "run", side_effect=fake_run):
            gate = contrib_check.c_gate([
                "src/rt/gpu_sdl3vk/ge_gpu.c", "tests/fixtures/cosim/cosim_selftest.c", "src/rt/hle.c",
            ])
        self.assertEqual(gate.status, contrib_check.FAIL)
        self.assertIn("src/rt/hle.c: ", gate.detail)
        self.assertIn("SKIP src/rt/gpu_sdl3vk/ge_gpu.c", gate.detail)
        self.assertIn("NOT_RUN tests/fixtures/cosim/cosim_selftest.c", gate.detail)

    def test_a_deleted_source_is_not_compiled(self) -> None:
        with mock.patch.object(contrib_check.subprocess, "run", side_effect=self._fail_if_compiled):
            gate = contrib_check.c_gate(["src/rt/no_such_file_any_more.c"])
        self.assertEqual(gate.status, contrib_check.NOT_RUN)


class TestStrictCompileOnUnchangedMain(unittest.TestCase):
    """The sources that failed the gate on unchanged `origin/main` no longer do.

    Each one either compiles, or reports why it could not be compiled here
    (`SKIP` for an absent SDK, `NOT_RUN` for an absent generated header).
    """

    SOURCES = (
        "tests/fixtures/audio_resampler_bench/audio_resampler_bench.c",
        "tests/native/code_capture_selftest.c",
        "tests/native/dispatch_isolation_selftest.c",
        "tests/native/domain_mode_selftest.c",
        "tests/native/ge_patch_tess_selftest.c",
        "tests/native/nkstate_selftest.c",
        "tests/native/psmf_media_selftest.c",
        "tests/native/videocodec_selftest.c",
        "tests/native/hle_thread_selftest.c",
        "tests/native/sched_selftest.c",
        "src/player/ui/player_ui_nk.c",
        "src/player/ui/scr_title.c",
        "src/player/ui/scr_welcome.c",
        "tests/native/test_player_screens.c",
        "src/rt/gpu_sdl3vk/ge_gpu.c",
        "tests/fixtures/cosim/cosim_selftest.c",
        "tests/native/texrepl_selftest.c",
        "src/rt/ge_vram_cli.c",
        "src/rt/h264_ffmpeg_sub/nk_h264_api.c",
        "android/toolchain/nk_ld_launcher.c",
        "tests/native/heap_selftest.c",
    )

    def test_no_unchanged_source_fails_the_strict_compile(self) -> None:
        if not (contrib_check.os.environ.get("CC") or contrib_check.find_tool("gcc")
                or contrib_check.find_tool("cc")):
            self.skipTest("no C compiler on PATH")
        for source in self.SOURCES:
            with self.subTest(source=source):
                gate = contrib_check.c_gate([source])
                if gate.status in (contrib_check.SKIP, contrib_check.NOT_RUN):
                    # Not compiled here: a skipped subtest, never a pass (AGENTS.md section 9).
                    self.skipTest(f"{gate.status}: {gate.detail}")
                self.assertEqual(gate.status, contrib_check.PASS, gate.detail)

    def test_an_uncompiled_source_is_reported_skipped_not_passed(self) -> None:
        """Failing-before: the test asserted only `!= FAIL`, so a source the gate never compiled
        (an absent SDK or generated header) counted as a pass."""
        for status in (contrib_check.SKIP, contrib_check.NOT_RUN):
            with self.subTest(status=status):
                inner = TestStrictCompileOnUnchangedMain("test_no_unchanged_source_fails_the_strict_compile")
                result = unittest.TestResult()
                with mock.patch.object(contrib_check, "find_tool", return_value="gcc"), \
                        mock.patch.object(contrib_check, "c_gate",
                                          return_value=contrib_check.Gate("C", status, "not compiled")):
                    inner.run(result)
                self.assertEqual(len(result.skipped), len(self.SOURCES), result.skipped)
                self.assertEqual(result.failures + result.errors, [])
        inner = TestStrictCompileOnUnchangedMain("test_no_unchanged_source_fails_the_strict_compile")
        result = unittest.TestResult()
        with mock.patch.object(contrib_check, "find_tool", return_value="gcc"), \
                mock.patch.object(contrib_check, "c_gate",
                                  return_value=contrib_check.Gate("C", "BLOCKED", "odd")):
            inner.run(result)
        self.assertEqual(len(result.failures), len(self.SOURCES))


class TestPublicationGateSplit(unittest.TestCase):
    """Only a maintainer can clear the generated-control findings."""

    def _run(self, audit_stdout: str, audit_returncode: int = 1):
        def fake_run(command, **kwargs):
            if "policy_sync.py" in " ".join(command):
                return _Completed(0, "policy sync: OK\n")
            return _Completed(audit_returncode, audit_stdout, "")

        with mock.patch.object(contrib_check.subprocess, "run", side_effect=fake_run):
            return contrib_check.publication_gate()

    def test_only_maintainer_side_findings_do_not_fail_a_contributor(self) -> None:
        policy, audit = self._run(f"{MAINTAINER_LINE}\n{SUMMARY_LINE}\n")
        self.assertEqual(policy.status, contrib_check.PASS)
        self.assertEqual(audit.status, contrib_check.MAINTAINER_SIDE)
        self.assertIn("PROVENANCE_CONTENT_MISMATCH", audit.detail)

    def test_a_contributor_fixable_finding_still_fails(self) -> None:
        _policy, audit = self._run(f"{MAINTAINER_LINE}\n{CONTRIBUTOR_LINE}\n{SUMMARY_LINE}\n")
        self.assertEqual(audit.status, contrib_check.FAIL)
        self.assertIn("POLICY_UNCLASSIFIED", audit.detail)
        self.assertNotIn("PROVENANCE_CONTENT_MISMATCH", audit.detail)

    def test_an_unclassified_new_path_is_a_contributor_problem(self) -> None:
        """Adding a file the policy does not classify is the author's own gap."""
        _policy, audit = self._run(f"{CONTRIBUTOR_LINE}\n{SUMMARY_LINE}\n")
        self.assertEqual(audit.status, contrib_check.FAIL)

    def test_a_clean_audit_passes(self) -> None:
        _policy, audit = self._run("publication audit: OK\n", audit_returncode=0)
        self.assertEqual(audit.status, contrib_check.PASS)

    def test_the_stale_control_hint_does_not_turn_maintainer_side_into_a_failure(self) -> None:
        """publish_audit prints its regen hint after a stale-control finding; the hint is not a finding."""
        import publish_audit

        _policy, audit = self._run(f"{MAINTAINER_LINE}\n{SUMMARY_LINE}\n{publish_audit.STALE_CONTROL_FIX}\n")
        self.assertEqual(audit.status, contrib_check.MAINTAINER_SIDE, audit.detail)

    def test_an_audit_without_a_complete_verdict_fails_rather_than_passes(self) -> None:
        """A killed, crashed or silent audit with no finding line never reports a pass."""
        for stdout, returncode in (("", 1), ("", -9), ("MemoryError\n", 1), ("", 0),
                                   ("publication audit: FAIL (0 findings)\n", 1)):
            with self.subTest(stdout=stdout, returncode=returncode):
                _policy, audit = self._run(stdout, audit_returncode=returncode)
                self.assertEqual(audit.status, contrib_check.FAIL)
                self.assertIn(f"exited {returncode}", audit.detail)

    def test_policy_drift_fails_before_the_audit_runs(self) -> None:
        def fake_run(command, **kwargs):
            if "policy_sync.py" in " ".join(command):
                return _Completed(1, "", "unclassified: tools/new.py")
            raise AssertionError("the audit must not run once the policy check failed")

        with mock.patch.object(contrib_check.subprocess, "run", side_effect=fake_run):
            policy, audit = contrib_check.publication_gate()
        self.assertEqual(policy.status, contrib_check.FAIL)
        self.assertEqual(audit.status, contrib_check.NOT_RUN)

    def test_the_maintainer_side_code_list_names_real_audit_codes(self) -> None:
        source = (ROOT / "tools" / "publish_audit.py").read_text(encoding="utf-8")
        for code in contrib_check.MAINTAINER_SIDE_CODES:
            self.assertIn(f'"{code}"', source, f"{code} is not a finding this audit can raise")


class TestMakeTargetWiring(unittest.TestCase):
    def test_the_makefile_exposes_contrib_check_through_the_help_catalog(self) -> None:
        makefile = read_makefile(ROOT)
        self.assertRegex(makefile, r"(?m)^contrib-check:")
        self.assertIn("tools/contrib_check.py", makefile)
        self.assertRegex(makefile, r"(?m)^\tcontrib-check \\$")
        self.assertRegex(
            makefile,
            r"(?m)^HELP_DESCRIPTION_contrib-check := .+$",
        )

    def test_the_target_runs_on_both_make_frontends(self) -> None:
        """mingw32-make and make share the recipe; nothing in it is host-specific."""
        makefile = read_makefile(ROOT)
        recipe = makefile.split("\ncontrib-check:\n", 1)[1].split("\n\n", 1)[0]
        self.assertIn("$(PYTHON)", recipe)
        for host_specific in ("mingw32", "cmd /c", "pwsh", "powershell"):
            self.assertNotIn(host_specific, recipe)


if __name__ == "__main__":
    unittest.main()
