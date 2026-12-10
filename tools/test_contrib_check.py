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
import copy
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
            contrib_check.python_test_modules(["tools/test_sched_invariants.py"]),
            ["tools.test_sched_invariants"],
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
        with mock.patch.object(contrib_check, "changed_paths", return_value=deleted), \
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
        for path in ("README.md", "docs/images/showcase-breakout.gif", "docs/images/brand/og-card-2.png"):
            with self.subTest(path=path):
                self.assertIn("tools.test_readme_images", contrib_check.python_test_modules([path]))
        # The match has edges: tools/README.md, other docs and a sibling directory do not select it.
        # (docs/README.md does: the module names the file name README.md, see #3361.)
        for path in ("docs/SETUP.md", "tools/README.md", "docs/images-old/x.png"):
            with self.subTest(refused=path):
                self.assertNotIn("tools.test_readme_images", contrib_check.python_test_modules([path]))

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
            contrib_check.python_test_modules(["ACCESSIBILITY" + ".md", "Makefile", "mk/build_common.mk"]),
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


_RESPELLINGS = ("alias", "loop", "parameter", "unpack", "walrus", "attribute")


def _respell_glob_owner(source: str, how: str) -> str:
    """*source* with the owner of each glob statement bound one step earlier: ``how`` is ``alias`` (``_o = owner``),
    ``loop`` (``for _o in [owner]``), ``parameter`` (a function the owner is passed to), ``unpack``
    (``_o, _p = owner, owner``), ``walrus`` (``if (_o := owner)``) or ``attribute`` (a class attribute)."""
    compound = (ast.If, ast.For, ast.AsyncFor, ast.While, ast.With, ast.AsyncWith, ast.Try, ast.FunctionDef,
                ast.AsyncFunctionDef, ast.ClassDef, ast.Match)
    counter = [0]

    class Replace(ast.NodeTransformer):
        def __init__(self, name: ast.expr) -> None:
            self.name = name
            self.owner: ast.expr | None = None

        def visit_Call(self, node: ast.Call) -> ast.AST:
            if self.owner is None and isinstance(node.func, ast.Attribute) and node.func.attr in {"glob", "rglob"}:
                self.owner = node.func.value
                node.func.value = self.name
                return node
            return self.generic_visit(node)

    def globs(node: ast.AST) -> bool:
        return any(isinstance(n, ast.Call) and isinstance(n.func, ast.Attribute) and n.func.attr in {"glob", "rglob"}
                   for n in ast.walk(node))

    def rewrite(body: list[ast.stmt]) -> list[ast.stmt]:
        out: list[ast.stmt] = []
        for stmt in body:
            if isinstance(stmt, compound):
                for field in ("body", "orelse", "finalbody"):
                    if isinstance(getattr(stmt, field, None), list):
                        setattr(stmt, field, rewrite(getattr(stmt, field)))
                if isinstance(stmt, ast.Try):
                    for handler in stmt.handlers:
                        handler.body = rewrite(handler.body)
                if isinstance(stmt, ast.Match):
                    for case in stmt.cases:
                        case.body = rewrite(case.body)
                out.append(stmt)
                continue
            if not globs(stmt):
                out.append(stmt)
                continue
            counter[0] += 1
            n = counter[0]
            name = f"_o{n}"
            replacer = Replace(ast.Name(id=name, ctx=ast.Load()))
            changed = replacer.visit(copy.deepcopy(stmt))
            owner = replacer.owner
            assert owner is not None
            store = ast.Name(id=name, ctx=ast.Store())
            if how == "alias":
                out += [ast.Assign(targets=[store], value=owner, lineno=0), changed]
            elif how == "loop":
                out.append(ast.For(target=store, iter=ast.List(elts=[owner], ctx=ast.Load()), body=[changed],
                                   orelse=[], lineno=0))
            elif how == "parameter":
                arguments = ast.arguments(posonlyargs=[], args=[ast.arg(arg=name)], kwonlyargs=[], kw_defaults=[],
                                          defaults=[])
                out += [ast.FunctionDef(name=f"_f{n}", args=arguments, body=[changed], decorator_list=[],
                                        returns=None, type_params=[], lineno=0),
                        ast.Expr(value=ast.Call(func=ast.Name(id=f"_f{n}", ctx=ast.Load()), args=[owner],
                                                keywords=[]))]
            elif how == "unpack":
                other = ast.Name(id=f"_p{n}", ctx=ast.Store())
                out += [ast.Assign(targets=[ast.Tuple(elts=[store, other], ctx=ast.Store())],
                                   value=ast.Tuple(elts=[owner, copy.deepcopy(owner)], ctx=ast.Load()), lineno=0),
                        changed]
            elif how == "walrus":
                out.append(ast.If(test=ast.NamedExpr(target=store, value=owner), body=[changed], orelse=[]))
            elif how == "attribute":
                holder = f"_H{n}"
                out.append(ast.ClassDef(name=holder, bases=[], keywords=[], decorator_list=[], type_params=[],
                                        body=[ast.Assign(targets=[ast.Name(id=f"v{n}", ctx=ast.Store())],
                                                         value=owner, lineno=0)]))
                changed = Replace(ast.Attribute(value=ast.Name(id=holder, ctx=ast.Load()), attr=f"v{n}",
                                                ctx=ast.Load())).visit(copy.deepcopy(stmt))
                out.append(changed)
            else:
                raise ValueError(how)
        return out

    tree = ast.parse(source)
    tree.body = rewrite(tree.body)
    ast.fix_missing_locations(tree)
    return ast.unparse(tree) + "\n"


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

    def test_selection_stays_focused_on_affected_modules(self) -> None:
        all_test_modules = list((ROOT / "tools").glob("test_*.py"))
        selected = contrib_check.python_test_modules(["tests/native/dispatch_isolation_selftest.c"])
        self.assertGreater(len(selected), 0)
        self.assertLess(len(selected), len(all_test_modules) // 10)
        # A file no module names and no TREE_READER_TESTS key matches selects nothing.
        self.assertEqual(
            contrib_check.python_test_modules(["tests/native/nonexistent_unreferenced_file.txt"]),
            [],
        )
        # A runtime change stays focused (review of #3706: a one-line src/rt/ace.c change had grown
        # from 6 modules to 20): the modules that name the file, plus the declared cheap tree
        # readers, never every module that reads the tree.
        cheap = {module for modules in contrib_check.TREE_READER_TESTS.values() for module in modules}
        for path in ("src/rt/ace.c", "src/rt/zz_new_unit.c", "tests/native/zz_new_selftest.c"):
            with self.subTest(path=path):
                selected = contrib_check.python_test_modules([path])
                self.assertLess(len(selected), len(all_test_modules) // 10)
                naming = contrib_check._source_tests_for_paths([path], ROOT)
                self.assertLessEqual(set(selected) - naming, cheap)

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
        self.assertFalse(guards & set(contrib_check.python_test_modules(["tests/native/zz_new_selftest.c"])))
        # tools/test_dispatch_fatal_policy.py walks src/rt and src/core through one loop name, and names
        # neither new file (second review of #3706: only its flat src/rt/*.c glob was seen).
        for path in ("src/core/zz_new.c", "src/core/sub/zz_new.h", "src/rt/zz_new.h", "src/rt/sub/zz_new.c"):
            with self.subTest(path=path):
                self.assertIn("tools.test_dispatch_fatal_policy", contrib_check.python_test_modules([path]))
        self.assertNotIn("tools.test_dispatch_fatal_policy", contrib_check.python_test_modules(["src/player/zz_new.c"]))
        # A class whose whole module is selected runs with it, not again on its own.
        both = contrib_check.python_test_modules(["src/rt/zz_new_unit.c", "tools/test_prereq_fetcher.py"])
        self.assertIn("tools.test_prereq_fetcher", both)
        self.assertNotIn("tools.test_prereq_fetcher.TestNetworkEgressAllowlist", both)

    def test_a_source_change_names_the_tree_readers_left_to_hosted_ci(self) -> None:
        """The review of #3706: the output named what it ran, not the tree readers it left to hosted CI."""
        hosted = sorted(contrib_check.TREE_READER_HOSTED_ONLY)
        self.assertEqual(contrib_check.hosted_tree_readers(["src/rt/zz_new.c"], []), hosted)
        self.assertEqual(contrib_check.hosted_tree_readers(["tests/native/zz_selftest.c"], []), hosted)
        self.assertEqual(contrib_check.hosted_tree_readers(["docs/zz.md", "tools/zz.py"], []), [])
        self.assertEqual(
            contrib_check.hosted_tree_readers(["src/rt/zz_new.c"], ["tools.test_nk_core"]),
            [module for module in hosted if module != "tools.test_nk_core"])
        gate = contrib_check.Gate("stub", contrib_check.PASS, "")
        out = io.StringIO()
        with contextlib.ExitStack() as stack:
            stack.enter_context(mock.patch.object(contrib_check, "changed_paths", return_value=["src/rt/zz_new.c"]))
            for name in ("ruff_gate", "unit_gate", "c_gate", "markdown_gate", "docs_gate", "purity_gate"):
                stack.enter_context(mock.patch.object(contrib_check, name, return_value=gate))
            stack.enter_context(mock.patch.object(contrib_check, "publication_gate", return_value=[gate]))
            stack.enter_context(redirect_stdout(out))
            contrib_check.run("HEAD")
        self.assertIn("  tree readers left to hosted CI: " + ", ".join(hosted) + "\n", out.getvalue())

    def test_every_tree_reader_is_declared_or_hosted_only(self) -> None:
        """A module that globs a src/ or tests/native/ folder is selected by a TREE_READER_TESTS key
        for every folder it lists, or is left to hosted CI with its reason; no entry is stale."""
        self.assertEqual(contrib_check.tree_reader_drift(), [])
        for module, reason in contrib_check.TREE_READER_HOSTED_ONLY.items():
            with self.subTest(module=module):
                self.assertRegex(reason, r"\d s hosted", f"{module}: give the reason and the hosted weight")
                self.assertIn(module, contrib_check.python_test_modules([f"tools/{module.removeprefix('tools.')}.py"]))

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

    def test_tree_readers_in_each_loop_alias_and_method_shape_are_found(self) -> None:
        """Shapes the drift guard missed (#3934): a loop over a module constant (annotated too), ``enumerate`` (with
        a positional ``start`` too), a
        comprehension over a written tuple, an alias of a folder, an alias of its ``glob`` method, and
        ``glob`` passed to ``map`` without a call.  Each module lists the folders it reads, and the guard
        reports each one that no TREE_READER_TESTS key selects."""
        header = """\
            from pathlib import Path
            ROOT = Path(__file__).resolve().parent.parent
            RT = ROOT / "src" / "rt"
            CORE = ROOT / "src" / "core"
            """
        shapes = {
            "test_loop_constant": """\
                FOLDERS = (RT, CORE)

                def files():
                    for directory in FOLDERS:
                        yield from directory.glob("*.c")
                """,
            "test_enumerate": """\
                def files():
                    for index, directory in enumerate((RT, CORE)):
                        yield from directory.glob("*.c")
                """,
            "test_enumerate_start": """\
                def files():
                    for index, directory in enumerate((RT, CORE), 1):
                        yield from directory.glob("*.c")
                """,
            "test_annotated_constant": """\
                FOLDERS: tuple[Path, ...] = (RT, CORE)

                def files():
                    for directory in FOLDERS:
                        yield from directory.glob("*.c")
                """,
            "test_comprehension": """\
                FILES = [path for directory in (RT, CORE) for path in directory.glob("*.c")]
                """,
            "test_alias_folder": """\
                folder = RT
                FILES = sorted(folder.glob("*.c"))
                """,
            "test_alias_method": """\
                listing = RT.glob
                FILES = sorted(listing("*.c"))
                """,
            "test_map": """\
                FILES = list(map(RT.glob, ["*.c"]))
                """,
        }
        expected = {
            "tools.test_loop_constant": {("src/rt", "*.c", False), ("src/core", "*.c", False)},
            "tools.test_enumerate": {("src/rt", "*.c", False), ("src/core", "*.c", False)},
            "tools.test_enumerate_start": {("src/rt", "*.c", False), ("src/core", "*.c", False)},
            "tools.test_annotated_constant": {("src/rt", "*.c", False), ("src/core", "*.c", False)},
            "tools.test_comprehension": {("src/rt", "*.c", False), ("src/core", "*.c", False)},
            "tools.test_alias_folder": {("src/rt", "*.c", False)},
            # A method named without its pattern lists any name, so the scan's pattern is ``*``.
            "tools.test_alias_method": {("src/rt", "*", False)},
            "tools.test_map": {("src/rt", "*", False)},
        }
        modules = {f"{name}.py": dedent(header) + dedent(text) for name, text in shapes.items()}
        with tempfile.TemporaryDirectory() as tmp:
            root = self._fake_root(tmp, ("src/rt", "src/core"), modules)
            found = contrib_check.tree_reading_modules(root, {})
            for module, scans in expected.items():
                with self.subTest(module=module):
                    self.assertEqual(found.get(module), frozenset(scans))
            # Unlisted, the guard reports every reader; a key that selects each folder clears them all.
            problems = contrib_check.tree_reader_drift(root, {}, {}, {})
            for module in expected:
                self.assertTrue(any(problem.startswith(module + " reads") for problem in problems), module)
            self.assertEqual(contrib_check.tree_reader_drift(root, {"src/": tuple(expected)}, {}, {}), [])

    #: Every shape the tree-reader guard is held to: ``followed`` reads each folder of ``BOTH`` below,
    #: ``reported`` is one the guard cannot follow, so ``tree_reader_unfollowed`` names it, and ``ignored`` is not a
    #: checkout read (a temporary folder, the docs).  The first line of each is a function or statement that
    #: globs; ``BOTH`` is ``(RT, CORE)``.
    _SHAPES_HEADER = """\
        from pathlib import Path
        ROOT = Path(__file__).resolve().parent.parent
        RT = ROOT / "src" / "rt"
        CORE = ROOT / "src" / "core"
        BOTH = (RT, CORE)
        """
    _FOLLOWED = {
        # enumerate: no start, a positional start, a keyword start, the iterable as a keyword
        "enumerate": "for i, d in enumerate(BOTH):\n    list(d.glob('*.c'))",
        "enumerate_pos_start": "for i, d in enumerate((RT, CORE), 1):\n    list(d.glob('*.c'))",
        "enumerate_kw_start": "for i, d in enumerate((RT, CORE), start=1):\n    list(d.glob('*.c'))",
        "enumerate_kw_iterable": "for i, d in enumerate(iterable=BOTH, start=2):\n    list(d.glob('*.c'))",
        # zip, reversed, sorted, list, tuple, set, filter, chain, and wrappers of wrappers
        "zip_first": "for d, pat in zip(BOTH, ('*.c', '*.h')):\n    list(d.glob(pat))",
        "zip_second": "for pat, d in zip(('*.c', '*.h'), BOTH):\n    list(d.glob(pat))",
        "zip_with_parameter": "def f(patterns):\n    for d, pat in zip(BOTH, patterns):\n        list(d.glob(pat))",
        "zip_strict_keyword": "for d, n in zip(BOTH, (1, 2), strict=True):\n    list(d.glob('*.c'))",
        "reversed": "for d in reversed(BOTH):\n    list(d.glob('*.c'))",
        "sorted_keywords": "for d in sorted(BOTH, key=str, reverse=True):\n    list(d.glob('*.c'))",
        "list_tuple_set": "for d in list(tuple(set(BOTH))):\n    list(d.glob('*.c'))",
        "filter": "for d in filter(None, BOTH):\n    list(d.glob('*.c'))",
        "chain": "from itertools import chain\nfor d in chain((RT,), (CORE,)):\n    list(d.glob('*.c'))",
        "chain_attribute": "import itertools\nfor d in itertools.chain(BOTH):\n    list(d.glob('*.c'))",
        "nested_wrappers": "for i, d in enumerate(reversed(sorted(BOTH))):\n    list(d.glob('*.c'))",
        "slice": "for d in BOTH[::-1]:\n    list(d.glob('*.c'))",
        "concatenation": "for d in (RT,) + (CORE,):\n    list(d.glob('*.c'))",
        "repetition": "for d in BOTH * 2:\n    list(d.glob('*.c'))",
        "star_in_literal": "for d in (*BOTH,):\n    list(d.glob('*.c'))",
        "conditional_sequence": "for d in (BOTH if ROOT else (RT, CORE)):\n    list(d.glob('*.c'))",
        "comprehension_iterable": "for d in [x for x in BOTH]:\n    list(d.glob('*.c'))",
        "pairs": "for name, d in (('rt', RT), ('core', CORE)):\n    list(d.glob('*.c'))",
        "dict_keys": "D = {RT: 1, CORE: 2}\nfor d in D:\n    list(d.glob('*.c'))",
        "dict_values": "D = {'a': RT, 'b': CORE}\nfor d in D.values():\n    list(d.glob('*.c'))",
        "dict_items": "D = {'a': RT, 'b': CORE}\nfor k, d in D.items():\n    list(d.glob('*.c'))",
        "set_comprehension": "X = {n for d in BOTH for n in d.glob('*.c')}",
        "dict_comprehension": "X = {d: list(d.glob('*.c')) for d in BOTH}",
        "generator": "X = sum(1 for d in BOTH for _ in d.glob('*.c'))",
        # module constants: plain, annotated, augmented, unpacked, walrus, class attribute
        "constant_annotated": "F: tuple[Path, ...] = (RT, CORE)\nfor d in F:\n    list(d.glob('*.c'))",
        "constant_annotated_list": "F: list[Path] = [RT, CORE]\nfor d in F:\n    list(d.glob('*.c'))",
        "constant_augmented": "F = (RT,)\nF += (CORE,)\nfor d in F:\n    list(d.glob('*.c'))",
        "constant_augmented_list": "F = [RT]\nF += [CORE]\nfor d in F:\n    list(d.glob('*.c'))",
        "constant_unpacked": "A, B = RT, CORE\nfor d in (A, B):\n    list(d.glob('*.c'))",
        "constant_unpacked_sequence": "A, B = (RT, CORE)\nF = (A, B)\nfor d in F:\n    list(d.glob('*.c'))",
        "constant_chained": "F = G = (RT, CORE)\nfor d in G:\n    list(d.glob('*.c'))",
        "constant_of_constants": "F = (RT,)\nG = (*F, CORE)\nfor d in G:\n    list(d.glob('*.c'))",
        "constant_walrus": "for d in (F := (RT, CORE)):\n    list(d.glob('*.c'))",
        "constant_walrus_reused": "for d in (F := (RT, CORE)):\n    pass\nfor d in F:\n    list(d.glob('*.c'))",
        "constant_class_attribute": ("class T:\n    F = (RT, CORE)\n    def f(self):\n"
                                     "        for d in self.F:\n            list(d.glob('*.c'))"),
        "constant_instance_attribute": ("class T:\n    def __init__(self):\n        self.F = (RT, CORE)\n"
                                         "    def f(self):\n        for d in self.F:\n            list(d.glob('*.c'))"),
        "constant_in_function": "def f():\n    F = (RT, CORE)\n    for d in F:\n        list(d.glob('*.c'))",
        # aliases: assignment, annotated, chained, unpacked, walrus, method, root, imported
        "alias": "d = RT\ne = CORE\nlist(d.glob('*.c'))\nlist(e.glob('*.c'))",
        "alias_chain": "a = RT\nb = a\nc = b\nlist(c.glob('*.c'))\nlist(CORE.glob('*.c'))",
        "alias_annotated": "d: Path = RT\nlist(d.glob('*.c'))\nlist(CORE.glob('*.c'))",
        "alias_multiple_targets": "a = b = RT\nlist(b.glob('*.c'))\nlist(CORE.glob('*.c'))",
        "alias_unpacked": "a, b = RT, CORE\nlist(a.glob('*.c'))\nlist(b.glob('*.c'))",
        "alias_walrus": "list((d := RT).glob('*.c'))\nlist(CORE.glob('*.c'))",
        "alias_method": "g = RT.glob\nlist(g('*.c'))\nlist(CORE.glob('*.c'))",
        "alias_resolve": "list(RT.resolve().glob('*.c'))\nlist(CORE.absolute().glob('*.c'))",
        "alias_conditional_owner": "list((RT if ROOT else CORE).glob('*.c'))",
        "alias_str_path": "list(Path(str(RT)).glob('*.c'))\nlist(CORE.glob('*.c'))",
        "root_annotated": ("R: Path = Path(__file__).resolve().parent.parent\nX = R / 'src' / 'rt'\n"
                           "list(X.glob('*.c'))\nlist(CORE.glob('*.c'))"),
        "root_unpacked": ("R, _ = Path(__file__).resolve().parent.parent, 0\nX = R / 'src' / 'rt'\n"
                          "list(X.glob('*.c'))\nlist(CORE.glob('*.c'))"),
        "import_name": "from tools.paths import RT as R\nlist(R.glob('*.c'))\nlist(CORE.glob('*.c'))",
        "import_module": "import tools.paths\nlist(tools.paths.RT.glob('*.c'))\nlist(CORE.glob('*.c'))",
        "import_module_alias": "import paths as p\nlist(p.RT.glob('*.c'))\nlist(CORE.glob('*.c'))",
        "import_from_package": "from tools import paths\nlist(paths.RT.glob('*.c'))\nlist(CORE.glob('*.c'))",
        "unbound_method": "list(Path.glob(RT, '*.c'))\nlist(Path.rglob(CORE, '*.c'))",
        "getattr_method": "list(getattr(RT, 'glob')('*.c'))\nlist(getattr(CORE, 'rglob')('*.c'))",
        # a container filled in place after it is bound
        "fill_append": "F = []\nF.append(RT)\nF.append(CORE)\nfor d in F:\n    list(d.glob('*.c'))",
        "fill_extend": "F = [RT]\nF.extend([CORE])\nfor d in F:\n    list(d.glob('*.c'))",
        "fill_extend_constant": "F = [RT]\nG = (CORE,)\nF.extend(G)\nfor d in F:\n    list(d.glob('*.c'))",
        "fill_insert": "F = [RT]\nF.insert(0, CORE)\nfor d in F:\n    list(d.glob('*.c'))",
        "fill_add": "F = set()\nF.add(RT)\nF.add(CORE)\nfor d in F:\n    list(d.glob('*.c'))",
        "fill_slice": "F = []\nF[:] = [RT, CORE]\nfor d in F:\n    list(d.glob('*.c'))",
        "fill_item": "D = {}\nD['rt'] = RT\nD['core'] = CORE\nfor d in D.values():\n    list(d.glob('*.c'))",
        "fill_item_list": "F = [None, None]\nF[0] = RT\nF[1] = CORE\nfor d in F:\n    list(d.glob('*.c'))",
        "fill_setdefault": "D = {}\nD.setdefault('rt', RT)\nD.setdefault('core', CORE)\nfor d in D.values():\n    list(d.glob('*.c'))",
        "fill_update": "D = {}\nD.update({'rt': RT})\nD.update(core=CORE)\nfor k, d in D.items():\n    list(d.glob('*.c'))",
        "fill_unbound": "F = []\nlist.append(F, RT)\nlist.extend(F, [CORE])\nfor d in F:\n    list(d.glob('*.c'))",
        "fill_attribute": ("class T:\n    def __init__(self):\n        self.F = []\n        self.F.append(RT)\n"
                           "        self.F.append(CORE)\n    def run(self):\n        for d in self.F:\n"
                           "            list(d.glob('*.c'))"),
        "fill_in_function": "F = []\ndef add():\n    F.append(RT)\n    F.append(CORE)\nfor d in F:\n    list(d.glob('*.c'))",
        "fill_through_alias": "F = []\nG = F\nG.append(RT)\nG.append(CORE)\nfor d in F:\n    list(d.glob('*.c'))",
        "fill_through_parameter": "def fill(out):\n    out.append(RT)\n    out.append(CORE)\nF = []\nfill(F)\nfor d in F:\n    list(d.glob('*.c'))",
        "import_alias_then_loop": "from paths import RT as R\nfor d in (R, CORE):\n    list(d.glob('*.c'))",
        # operators and calls that build a container, a comprehension, an unpacking, a rebinding (#3934)
        "u_set_or_lit": ("S = {RT} | {CORE}\n"
                          "for d in S:\n"
                          "    list(d.glob('*.c'))"),
        "u_set_or_names": ("A = {RT}\n"
                            "B = {CORE}\n"
                            "S = A | B\n"
                            "for d in S:\n"
                            "    list(d.glob('*.c'))"),
        "u_set_xor": ("S = {RT} ^ {CORE}\n"
                       "for d in S:\n"
                       "    list(d.glob('*.c'))"),
        "u_set_inter_upd": ("S = {RT, CORE}\n"
                             "S.intersection_update({CORE})\n"
                             "for d in S:\n"
                             "    list(d.glob('*.c'))"),
        "u_set_diff_upd": ("S = {RT, CORE}\n"
                            "S.difference_update({RT})\n"
                            "for d in S:\n"
                            "    list(d.glob('*.c'))"),
        "u_set_symdiff_upd": ("S = {RT}\n"
                               "S.symmetric_difference_update({CORE})\n"
                               "for d in S:\n"
                               "    list(d.glob('*.c'))"),
        "d_or_lit": ("D = {'a': RT} | {'b': CORE}\n"
                      "for d in D.values():\n"
                      "    list(d.glob('*.c'))"),
        "d_or_names": ("A = {'a': RT}\n"
                        "B = {'b': CORE}\n"
                        "D = A | B\n"
                        "for d in D.values():\n"
                        "    list(d.glob('*.c'))"),
        "d_or_right_self": ("D = {'a': RT}\n"
                             "D = {'b': CORE} | D\n"
                             "for d in D.values():\n"
                             "    list(d.glob('*.c'))"),
        "d_or_items": ("A = {'a': RT}\n"
                        "B = {'b': CORE}\n"
                        "D = A | B\n"
                        "for k, d in D.items():\n"
                        "    list(d.glob('*.c'))"),
        "d_or_keys_names": ("A = {RT: 1}\n"
                             "B = {CORE: 2}\n"
                             "D = A | B\n"
                             "for d in D:\n"
                             "    list(d.glob('*.c'))"),
        "d_star": ("A = {'a': RT}\n"
                    "D = {**A, 'b': CORE}\n"
                    "for d in D.values():\n"
                    "    list(d.glob('*.c'))"),
        "d_star_only": ("A = {'a': RT}\n"
                         "B = {'b': CORE}\n"
                         "D = {**A, **B}\n"
                         "for d in D.values():\n"
                         "    list(d.glob('*.c'))"),
        "d_call_kw": ("D = dict(a=RT, b=CORE)\n"
                       "for d in D.values():\n"
                       "    list(d.glob('*.c'))"),
        "d_call_base_kw": ("A = {'a': RT}\n"
                            "D = dict(A, b=CORE)\n"
                            "for d in D.values():\n"
                            "    list(d.glob('*.c'))"),
        "d_call_copy": ("A = {'a': RT, 'b': CORE}\n"
                         "D = dict(A)\n"
                         "for d in D.values():\n"
                         "    list(d.glob('*.c'))"),
        "d_copy": ("A = {'a': RT, 'b': CORE}\n"
                    "D = A.copy()\n"
                    "for d in D.values():\n"
                    "    list(d.glob('*.c'))"),
        "d_update_union": ("D = {'a': RT}\n"
                            "D.update({'b': CORE})\n"
                            "for d in D.values():\n"
                            "    list(d.glob('*.c'))"),
        "l_comp_plain": ("L = [d for d in (RT, CORE)]\n"
                          "for d in L:\n"
                          "    list(d.glob('*.c'))"),
        "l_comp_if": ("L = [d for d in (RT, CORE) if d]\n"
                       "for d in L:\n"
                       "    list(d.glob('*.c'))"),
        "l_set_comp": ("L = {d for d in (RT, CORE)}\n"
                        "for d in L:\n"
                        "    list(d.glob('*.c'))"),
        "l_gen": ("L = (d for d in (RT, CORE))\n"
                   "for d in L:\n"
                   "    list(d.glob('*.c'))"),
        "l_list_call": ("L = list((RT, CORE))\n"
                         "for d in L:\n"
                         "    list(d.glob('*.c'))"),
        "l_tuple_call": ("L = tuple([RT, CORE])\n"
                          "for d in L:\n"
                          "    list(d.glob('*.c'))"),
        "l_set_call": ("L = set((RT, CORE))\n"
                        "for d in L:\n"
                        "    list(d.glob('*.c'))"),
        "l_frozenset": ("L = frozenset((RT, CORE))\n"
                         "for d in L:\n"
                         "    list(d.glob('*.c'))"),
        "l_sorted_key": ("L = sorted((RT, CORE), key=str)\n"
                          "for d in L:\n"
                          "    list(d.glob('*.c'))"),
        "l_filter": ("L = list(filter(None, (RT, CORE)))\n"
                      "for d in L:\n"
                      "    list(d.glob('*.c'))"),
        "l_star": ("L = [*(RT,), CORE]\n"
                    "for d in L:\n"
                    "    list(d.glob('*.c'))"),
        "l_star_names": ("A = [RT]\n"
                          "B = [CORE]\n"
                          "L = [*A, *B]\n"
                          "for d in L:\n"
                          "    list(d.glob('*.c'))"),
        "l_plus": ("L = [RT] + [CORE]\n"
                    "for d in L:\n"
                    "    list(d.glob('*.c'))"),
        "l_plus_names": ("A = [RT]\n"
                          "B = [CORE]\n"
                          "L = A + B\n"
                          "for d in L:\n"
                          "    list(d.glob('*.c'))"),
        "l_times": ("L = [RT, CORE] * 2\n"
                     "for d in L:\n"
                     "    list(d.glob('*.c'))"),
        "l_rtimes": ("L = 2 * [RT, CORE]\n"
                      "for d in L:\n"
                      "    list(d.glob('*.c'))"),
        "l_iadd": ("L = [RT]\n"
                    "L += [CORE]\n"
                    "for d in L:\n"
                    "    list(d.glob('*.c'))"),
        "l_ifexp": ("import sys\n"
                     "L = [RT] if sys.argv else [CORE]\n"
                     "for d in L:\n"
                     "    list(d.glob('*.c'))"),
        "l_walrus": ("(L := [RT, CORE])\n"
                      "for d in L:\n"
                      "    list(d.glob('*.c'))"),
        "l_unpack_plain": ("a, b = RT, CORE\n"
                            "for d in (a, b):\n"
                            "    list(d.glob('*.c'))"),
        "l_unpack_names": ("a, b = (RT, CORE)\n"
                            "for d in [a, b]:\n"
                            "    list(d.glob('*.c'))"),
        "l_slice": ("L = (RT, CORE)[:1] + (CORE,)\n"
                     "for d in L:\n"
                     "    list(d.glob('*.c'))"),
        "l_reverse_call": ("L = [RT, CORE]\n"
                            "L.reverse()\n"
                            "for d in L:\n"
                            "    list(d.glob('*.c'))"),
        "l_pop": ("L = [RT, CORE]\n"
                   "L.pop()\n"
                   "for d in L:\n"
                   "    list(d.glob('*.c'))"),
        "l_extend_union": ("L = [RT]\n"
                            "L.extend([CORE] + [])\n"
                            "for d in L:\n"
                            "    list(d.glob('*.c'))"),
        "l_insert": ("L = [RT]\n"
                      "L.insert(0, CORE)\n"
                      "for d in L:\n"
                      "    list(d.glob('*.c'))"),
        "l_slice_assign": ("L = [RT]\n"
                            "L[1:] = [CORE]\n"
                            "for d in L:\n"
                            "    list(d.glob('*.c'))"),
        "l_item_assign": ("L = [RT, RT]\n"
                           "L[1] = CORE\n"
                           "for d in L:\n"
                           "    list(d.glob('*.c'))"),
        "l_del": ("L = [RT, CORE, CORE]\n"
                   "del L[0]\n"
                   "for d in L:\n"
                   "    list(d.glob('*.c'))"),
        "l_extend_name": ("A = [CORE]\n"
                           "L = [RT]\n"
                           "L.extend(A)\n"
                           "for d in L:\n"
                           "    list(d.glob('*.c'))"),
        "l_iadd_name": ("A = [CORE]\n"
                         "L = [RT]\n"
                         "L += A\n"
                         "for d in L:\n"
                         "    list(d.glob('*.c'))"),
        "l_iadd_tuple": ("L = (RT,)\n"
                          "L += (CORE,)\n"
                          "for d in L:\n"
                          "    list(d.glob('*.c'))"),
        "d_update_kw": ("D = {'a': RT}\n"
                         "D.update(b=CORE)\n"
                         "for d in D.values():\n"
                         "    list(d.glob('*.c'))"),
        "d_setitem_attr": ("class C:\n"
                            "    D = {'a': RT}\n"
                            "C.D['b'] = CORE\n"
                            "for d in C.D.values():\n"
                            "    list(d.glob('*.c'))"),
        "d_items_unpack": ("D = {'a': RT, 'b': CORE}\n"
                            "for k, d in sorted(D.items()):\n"
                            "    list(d.glob('*.c'))"),
        "d_view_wrap": ("D = {'a': RT, 'b': CORE}\n"
                         "for d in list(D.values()):\n"
                         "    list(d.glob('*.c'))"),
        "l_nested_tuple": ("T = ((RT, 1), (CORE, 2))\n"
                            "for d, n in T:\n"
                            "    list(d.glob('*.c'))"),
        "l_classattr_tuple": ("class C:\n"
                               "    DIRS = (RT, CORE)\n"
                               "    def run(self):\n"
                               "        for d in self.DIRS:\n"
                               "            list(d.glob('*.c'))"),
        "l_classattr_cls": ("class C:\n"
                             "    DIRS = (RT, CORE)\n"
                             "    @classmethod\n"
                             "    def run(cls):\n"
                             "        for d in cls.DIRS:\n"
                             "            list(d.glob('*.c'))"),
        "l_slots_init": ("class C:\n"
                          "    def __init__(self):\n"
                          "        self.dirs = [RT, CORE]\n"
                          "    def run(self):\n"
                          "        for d in self.dirs:\n"
                          "            list(d.glob('*.c'))"),
        "l_ann_assign": ("L: list[Path] = [RT, CORE]\n"
                          "for d in L:\n"
                          "    list(d.glob('*.c'))"),
        "l_ann_noval_then": ("L: list[Path]\n"
                              "L = [RT, CORE]\n"
                              "for d in L:\n"
                              "    list(d.glob('*.c'))"),
        "l_global_stmt": ("L = [RT]\n"
                           "def f():\n"
                           "    global L\n"
                           "    L = [RT, CORE]\n"
                           "f()\n"
                           "for d in L:\n"
                           "    list(d.glob('*.c'))"),
        "l_match": ("x = 1\n"
                     "match x:\n"
                     "    case 1:\n"
                     "        L = [RT, CORE]\n"
                     "for d in L:\n"
                     "    list(d.glob('*.c'))"),
        "l_except_as": ("L = [RT]\n"
                         "for d in (*L, CORE):\n"
                         "    list(d.glob('*.c'))"),
        "l_comp_in_call": "print([list(d.glob('*.c')) for d in (RT, CORE)])",
        "l_comp_nested_glob": "x = [[p for p in d.glob('*.c')] for d in (RT, CORE)]",
        "l_genexp_arg": "n = sum(len(list(d.glob('*.c'))) for d in (RT, CORE))",
        "l_zip_strict": ("for d, n in zip((RT, CORE), 'ab', strict=True):\n"
                          "    list(d.glob('*.c'))"),
        "l_enumerate_start_kw": ("for i, d in enumerate((RT, CORE), start=2):\n"
                                  "    list(d.glob('*.c'))"),
        "l_reversed_sorted": ("for d in reversed(sorted((RT, CORE))):\n"
                               "    list(d.glob('*.c'))"),
        "l_set_literal_loop": ("for d in {RT, CORE}:\n"
                                "    list(d.glob('*.c'))"),
        "l_dict_literal_loop": ("for d in {RT: 1, CORE: 2}:\n"
                                 "    list(d.glob('*.c'))"),
        "l_tuple_unpack_loop": ("for (d,) in ((RT,), (CORE,)):\n"
                                 "    list(d.glob('*.c'))"),
        "l_async": ("async def f():\n"
                     "    for d in (RT, CORE):\n"
                     "        list(d.glob('*.c'))"),
    }
    _REPORTED = {
        # a function or a conditional the guard does not follow
        "function_result": "def folders():\n    return BOTH\nfor d in folders():\n    list(d.glob('*.c'))",
        "generator_function": "def folders():\n    yield RT\n    yield CORE\nfor d in folders():\n    list(d.glob('*.c'))",
        "conditional_alias": "d = RT if ROOT else CORE\nlist(d.glob('*.c'))",
        "parent_of_folder": "list(RT.parent.glob('*.c'))",
        "parameter": "def scan(d):\n    return list(d.glob('*.c'))\nscan(RT)",
        "parameter_keyword": "def scan(*, d):\n    return list(d.glob('*.c'))\nscan(d=CORE)",
        "parameter_default": "def scan(d=RT):\n    return list(d.glob('*.c'))",
        "method_parameter": ("class T:\n    def scan(self, d):\n        return list(d.glob('*.c'))\n"
                             "    def run(self):\n        self.scan(RT)"),
        "path_part_from_loop": "for n in ('rt', 'core'):\n    list((ROOT / 'src' / n).glob('*.c'))",
        "path_part_from_call": "list(ROOT.joinpath('src', ROOT.name).glob('*.c'))",
        "path_part_under_folder": "def f(n):\n    return list((RT / n).glob('*.c'))",
        # a sequence the guard cannot follow
        "map_over_folders": "for d in map(Path, BOTH):\n    list(d.glob('*.c'))",
        "comprehension_of_paths": "for d in [x / 'sub' for x in BOTH]:\n    list(d.glob('*.c'))",
        "constant_computed_part": ("def more():\n    return []\nF = (RT,)\nF += more()\n"
                                   "for d in F:\n    list(d.glob('*.c'))"),
        "constant_partly_computed": "def more():\n    return []\nF = (RT, *more())\nfor d in F:\n    list(d.glob('*.c'))",
        "unpacked_call": "def pair(x):\n    return x, x\na, b = pair(RT)\nlist(a.glob('*.c'))",
        "starred_target": "for first, *rest in (BOTH,):\n    list(first.glob('*.c'))",
        "subscript_of_constant": "list(BOTH[0].parent.glob('*.c'))",
        "zip_computed": "def f(more):\n    for d, e in zip(BOTH, more):\n        list(e.glob('*.c'))",
        "enumerate_of_call": "def g(x):\n    return x\nfor i, d in enumerate(g(BOTH)):\n    list(d.glob('*.c'))",
        "walrus_of_call": "def g(x):\n    return x\nfor d in (F := g(BOTH)):\n    list(d.glob('*.c'))",
        "nested_loop_over_loop_variable": ("for a in BOTH:\n    for b in (a, a / 'sub'):\n"
                                           "        list(b.glob('*.c'))"),
        "attribute_of_instance": ("class T:\n    def __init__(self, x):\n        self.d = pick(RT)\n"
                                  "    def f(self):\n        return list(self.d.glob('*.c'))"),
        # a function that runs on a folder another call hands it
        "lambda_callback": "list(map(lambda d: list(d.glob('*.c')), BOTH))",
        "function_callback": "def visit(d):\n    return list(d.glob('*.c'))\nlist(map(visit, BOTH))",
        "partial": "from functools import partial\ndef scan(d, p):\n    return list(d.glob(p))\npartial(scan, RT)",
        "constructor": ("class S:\n    def __init__(self, folder):\n        self.folder = folder\n"
                        "    def run(self):\n        return list(self.folder.glob('*.c'))\nS(RT).run()"),
        # a container filled in place with something the guard cannot read
        "fill_extend_computed": "def more():\n    return []\nF = [RT]\nF.extend(more())\nfor d in F:\n    list(d.glob('*.c'))",
        "fill_update_computed": "def more():\n    return {}\nD = {'a': RT}\nD.update(more())\nfor d in D.values():\n    list(d.glob('*.c'))",
        "fill_append_computed": "def pick(x):\n    return x\nF = []\nF.append(pick(RT))\nfor d in F:\n    list(d.glob('*.c'))",
        "fill_item_computed": "def pick(x):\n    return x\nD = {}\nD['k'] = pick(RT)\nfor d in D.values():\n    list(d.glob('*.c'))",
        "fill_empty_then_derived": "F = []\nF.append(RT.parent)\nfor d in F:\n    list(d.glob('*.c'))",
        # a fill whose value is a parameter, a mapping grown by an operator
        "fill_value_from_parameter": ("F = [RT]\ndef add(x):\n    F.append(x)\nadd(CORE)\n"
                                      "for d in F:\n    list(d.glob('*.c'))"),
        "fill_value_from_method": ("class T:\n    def __init__(self):\n        self.F = [RT]\n"
                                   "    def add(self, x):\n        self.F.append(x)\n"
                                   "    def run(self):\n        self.add(CORE)\n        for d in self.F:\n"
                                   "            list(d.glob('*.c'))"),
        "fill_item_from_parameter": ("D = {'a': RT}\ndef put(k, v):\n    D[k] = v\nput('b', CORE)\n"
                                     "for d in D.values():\n    list(d.glob('*.c'))"),
        "dict_union_assignment": "D = {'a': RT}\nD |= {'b': CORE}\nfor d in D.values():\n    list(d.glob('*.c'))",
        "dict_union_keys": "D = {RT: 1}\nD |= {CORE: 2}\nfor d in D.keys():\n    list(d.glob('*.c'))",
        "set_union_assignment": "S = {RT}\nS |= {CORE}\nfor d in S:\n    list(d.glob('*.c'))",
        # a method called without its folder, or a folder changed after it is named
        "unbound_method_mapped": "list(map(Path.glob, BOTH, ['*.c'] * 2))",
        "method_caller": "from operator import methodcaller\nlist(methodcaller('glob', '*.c')(RT))",
        "rebound_with_division": "d = RT\nd /= 'sub'\nlist(d.glob('*.c'))",
        # a name another tools module holds a folder in that the guard cannot read
        "import_unfollowed_name": "from tools.paths import SORTED\nfor d in SORTED:\n    list(d.glob('*.c'))",
        "import_unfollowed_attribute": "import tools.paths\nfor d in tools.paths.SORTED:\n    list(d.glob('*.c'))",
        # a loop that takes a parameter, an operator or a call the guard follows only in part, a path built from text
        "u_set_sub": ("S = {RT, CORE} - {RT}\n"
                       "for d in S:\n"
                       "    list(d.glob('*.c'))"),
        "u_set_and": ("S = {RT, CORE} & {CORE}\n"
                       "for d in S:\n"
                       "    list(d.glob('*.c'))"),
        "u_set_or_right_self": ("S = {RT}\n"
                                 "S = {CORE} | S\n"
                                 "for d in S:\n"
                                 "    list(d.glob('*.c'))"),
        "u_set_xor_aug": ("S = {RT}\n"
                           "S ^= {CORE}\n"
                           "for d in S:\n"
                           "    list(d.glob('*.c'))"),
        "u_set_and_aug": ("S = {RT, CORE}\n"
                           "S &= {CORE}\n"
                           "for d in S:\n"
                           "    list(d.glob('*.c'))"),
        "u_set_sub_aug": ("S = {RT, CORE}\n"
                           "S -= {RT}\n"
                           "for d in S:\n"
                           "    list(d.glob('*.c'))"),
        "u_set_union_m": ("S = {RT}.union({CORE})\n"
                           "for d in S:\n"
                           "    list(d.glob('*.c'))"),
        "u_set_union_names": ("A = {RT}\n"
                               "B = {CORE}\n"
                               "S = A.union(B)\n"
                               "for d in S:\n"
                               "    list(d.glob('*.c'))"),
        "u_set_inter_m": ("S = {RT, CORE}.intersection({CORE})\n"
                           "for d in S:\n"
                           "    list(d.glob('*.c'))"),
        "u_set_diff_m": ("S = {RT, CORE}.difference({RT})\n"
                          "for d in S:\n"
                          "    list(d.glob('*.c'))"),
        "u_set_symdiff_m": ("S = {RT}.symmetric_difference({CORE})\n"
                             "for d in S:\n"
                             "    list(d.glob('*.c'))"),
        "u_set_copy": ("S = {RT, CORE}.copy()\n"
                        "for d in S:\n"
                        "    list(d.glob('*.c'))"),
        "u_set_copy_name": ("A = {RT, CORE}\n"
                             "S = A.copy()\n"
                             "for d in S:\n"
                             "    list(d.glob('*.c'))"),
        "d_call_pairs": ("D = dict([('a', RT), ('b', CORE)])\n"
                          "for d in D.values():\n"
                          "    list(d.glob('*.c'))"),
        "d_fromkeys": ("D = dict.fromkeys((RT, CORE))\n"
                        "for d in D:\n"
                        "    list(d.glob('*.c'))"),
        "d_comp_keys": ("D = {d: 1 for d in (RT, CORE)}\n"
                         "for d in D:\n"
                         "    list(d.glob('*.c'))"),
        "d_comp_values": ("D = {n: d for n, d in (('a', RT), ('b', CORE))}\n"
                           "for d in D.values():\n"
                           "    list(d.glob('*.c'))"),
        "d_comp_derived": ("D = {n: RT / n for n in ('a', 'b')}\n"
                            "for d in D.values():\n"
                            "    list(d.glob('*.c'))"),
        "d_mappingproxy": ("import types\n"
                            "A = {'a': RT, 'b': CORE}\n"
                            "D = types.MappingProxyType(A)\n"
                            "for d in D.values():\n"
                            "    list(d.glob('*.c'))"),
        "d_dict_zip": ("D = dict(zip('ab', (RT, CORE)))\n"
                        "for d in D.values():\n"
                        "    list(d.glob('*.c'))"),
        "d_subscript_get": ("D = {'a': RT, 'b': CORE}\n"
                             "X = D['a']\n"
                             "for d in (X,):\n"
                             "    list(d.glob('*.c'))"),
        "d_get": ("D = {'a': RT, 'b': CORE}\n"
                   "X = D.get('a')\n"
                   "for d in (X,):\n"
                   "    list(d.glob('*.c'))"),
        "l_comp_expr": ("L = [d / 'x' for d in (RT, CORE)]\n"
                         "for d in L:\n"
                         "    list(d.glob('*.c'))"),
        "l_comp_two": ("G = ((RT,), (CORE,))\n"
                        "L = [d for g in G for d in g]\n"
                        "for d in L:\n"
                        "    list(d.glob('*.c'))"),
        "l_comp_nested_lit": ("L = [d for g in ((RT,), (CORE,)) for d in g]\n"
                               "for d in L:\n"
                               "    list(d.glob('*.c'))"),
        "l_map": ("L = list(map(lambda d: d, (RT, CORE)))\n"
                   "for d in L:\n"
                   "    list(d.glob('*.c'))"),
        "l_map_ident": ("L = map(Path, (RT, CORE))\n"
                         "for d in L:\n"
                         "    list(d.glob('*.c'))"),
        "l_rplus": ("L = [RT]\n"
                     "L = [CORE] + L\n"
                     "for d in L:\n"
                     "    list(d.glob('*.c'))"),
        "l_imul": ("L = [RT, CORE]\n"
                    "L *= 2\n"
                    "for d in L:\n"
                    "    list(d.glob('*.c'))"),
        "l_boolop": ("import sys\n"
                      "L = [RT] or [CORE]\n"
                      "for d in L:\n"
                      "    list(d.glob('*.c'))"),
        "l_unpack_star": ("a, *rest = (RT, CORE)\n"
                           "for d in (a, *rest):\n"
                           "    list(d.glob('*.c'))"),
        "l_unpack_swap": ("a, b = RT, CORE\n"
                           "a, b = b, a\n"
                           "for d in (a, b):\n"
                           "    list(d.glob('*.c'))"),
        "l_index": ("L = (RT, CORE)\n"
                     "X = L[1]\n"
                     "for d in (X,):\n"
                     "    list(d.glob('*.c'))"),
        "l_index_loop": ("L = (RT, CORE)\n"
                          "for d in (L[0], L[1]):\n"
                          "    list(d.glob('*.c'))"),
        "l_chain_from": ("import itertools\n"
                          "L = itertools.chain.from_iterable([(RT,), (CORE,)])\n"
                          "for d in L:\n"
                          "    list(d.glob('*.c'))"),
        "l_chain_star": ("import itertools\n"
                          "G = [(RT,), (CORE,)]\n"
                          "L = itertools.chain(*G)\n"
                          "for d in L:\n"
                          "    list(d.glob('*.c'))"),
        "l_islice": ("import itertools\n"
                      "L = itertools.islice((RT, CORE), 2)\n"
                      "for d in L:\n"
                      "    list(d.glob('*.c'))"),
        "l_cycle": ("import itertools\n"
                     "L = itertools.cycle((RT, CORE))\n"
                     "for d in L:\n"
                     "    list(d.glob('*.c'))"),
        "l_product": ("import itertools\n"
                       "L = itertools.product((RT, CORE), ('a',))\n"
                       "for d in (p[0] for p in L):\n"
                       "    list(d.glob('*.c'))"),
        "l_sum": ("G = [[RT], [CORE]]\n"
                   "L = sum(G, [])\n"
                   "for d in L:\n"
                   "    list(d.glob('*.c'))"),
        "l_deque": ("import collections\n"
                     "L = collections.deque((RT, CORE))\n"
                     "for d in L:\n"
                     "    list(d.glob('*.c'))"),
        "l_next": ("X = next(iter((RT, CORE)))\n"
                    "for d in (X,):\n"
                    "    list(d.glob('*.c'))"),
        "l_max": ("X = max(RT, CORE)\n"
                   "for d in (X,):\n"
                   "    list(d.glob('*.c'))"),
        "l_lambda": ("f = lambda: RT\n"
                      "X = f()\n"
                      "for d in (X,):\n"
                      "    list(d.glob('*.c'))"),
        "l_loop_var_after": ("for d in (RT, CORE):\n"
                              "    pass\n"
                              "for d in (d,):\n"
                              "    list(d.glob('*.c'))"),
        "l_functools_reduce": ("import functools\n"
                                "L = functools.reduce(lambda a, b: a + b, [[RT], [CORE]])\n"
                                "for d in L:\n"
                                "    list(d.glob('*.c'))"),
        "p_fstring": ("n = 'rt'\n"
                       "X = Path(f'src/{n}')\n"
                       "for d in (X,):\n"
                       "    list(d.glob('*.c'))"),
        "p_fstring_root": ("n = 'rt'\n"
                            "X = Path(f'{ROOT}/src/{n}')\n"
                            "for d in (X,):\n"
                            "    list(d.glob('*.c'))"),
        "p_osjoin_computed": ("import os\n"
                               "n = 'rt'\n"
                               "X = Path(os.path.join(ROOT, 'src', n))\n"
                               "for d in (X,):\n"
                               "    list(d.glob('*.c'))"),
        "p_str_concat": ("X = Path(str(ROOT) + '/src/rt')\n"
                          "for d in (X,):\n"
                          "    list(d.glob('*.c'))"),
        "p_str_format": ("X = Path('{}/src/rt'.format(ROOT))\n"
                          "for d in (X,):\n"
                          "    list(d.glob('*.c'))"),
        "p_join_str": ("X = Path('/'.join([str(ROOT), 'src', 'rt']))\n"
                        "for d in (X,):\n"
                        "    list(d.glob('*.c'))"),
        "p_percent": ("X = Path('%s/src/rt' % ROOT)\n"
                       "for d in (X,):\n"
                       "    list(d.glob('*.c'))"),
        "p_with_name": ("X = (RT / 'x').with_name('rt')\n"
                         "for d in (X,):\n"
                         "    list(d.glob('*.c'))"),
        "p_parent_div": ("X = CORE.parent / 'rt'\n"
                          "for d in (X,):\n"
                          "    list(d.glob('*.c'))"),
        "p_relative": ("X = Path('src') / 'rt'\n"
                        "for d in (X,):\n"
                        "    list(d.glob('*.c'))"),
        "p_rel_computed": ("n = 'rt'\n"
                            "X = Path('src') / n\n"
                            "for d in (X,):\n"
                            "    list(d.glob('*.c'))"),
        "r_branch": ("import sys\n"
                      "X = RT\n"
                      "if sys.argv:\n"
                      "    X = CORE\n"
                      "list(X.glob('*.c'))"),
        "r_ifexp": ("import sys\n"
                     "X = RT if sys.argv else CORE\n"
                     "list(X.glob('*.c'))"),
        "r_two_stmts": ("X = RT\n"
                         "X = CORE\n"
                         "list(X.glob('*.c'))"),
        "r_swap": ("a, b = RT, CORE\n"
                    "a, b = b, a\n"
                    "for d in (a, b):\n"
                    "    list(d.glob('*.c'))"),
        "r_func": ("def f(c):\n"
                    "    X = RT\n"
                    "    if c:\n"
                    "        X = CORE\n"
                    "    return list(X.glob('*.c'))"),
        "r_try": ("try:\n"
                   "    X = RT\n"
                   "except Exception:\n"
                   "    X = CORE\n"
                   "list(X.glob('*.c'))"),
        "r_for_else": ("for X in (RT, CORE):\n"
                        "    pass\n"
                        "list(X.glob('*.c'))"),
        "r_with": ("X = RT\n"
                    "for _ in range(2):\n"
                    "    list(X.glob('*.c'))\n"
                    "    X = CORE"),
        "r_alias_chain": ("A = RT\n"
                           "B = A\n"
                           "A = CORE\n"
                           "list(B.glob('*.c'))\n"
                           "list(A.glob('*.c'))"),
        "s_update_list": ("S = {RT}\n"
                           "S.update([CORE])\n"
                           "for d in S:\n"
                           "    list(d.glob('*.c'))"),
        "s_update_name": ("A = [CORE]\n"
                           "S = {RT}\n"
                           "S.update(A)\n"
                           "for d in S:\n"
                           "    list(d.glob('*.c'))"),
        "s_ior_name": ("A = {CORE}\n"
                        "S = {RT}\n"
                        "S |= A\n"
                        "for d in S:\n"
                        "    list(d.glob('*.c'))"),
        "s_ior_call": ("S = {RT}\n"
                        "S |= set((CORE,))\n"
                        "for d in S:\n"
                        "    list(d.glob('*.c'))"),
        "d_ior_name": ("A = {'b': CORE}\n"
                        "D = {'a': RT}\n"
                        "D |= A\n"
                        "for d in D.values():\n"
                        "    list(d.glob('*.c'))"),
        "d_update_name": ("A = {'b': CORE}\n"
                           "D = {'a': RT}\n"
                           "D.update(A)\n"
                           "for d in D.values():\n"
                           "    list(d.glob('*.c'))"),
        "d_nested": ("D = {'x': {'a': RT}}\n"
                      "D['x']['b'] = CORE\n"
                      "for d in D['x'].values():\n"
                      "    list(d.glob('*.c'))"),
        "d_nested_lit": ("D = {'x': (RT, CORE)}\n"
                          "for d in D['x']:\n"
                          "    list(d.glob('*.c'))"),
        "d_list_values": ("D = {'a': [RT], 'b': [CORE]}\n"
                           "for g in D.values():\n"
                           "    for d in g:\n"
                           "        list(d.glob('*.c'))"),
        "l_star_arg_call": ("def scan(*ds):\n"
                             "    for d in ds:\n"
                             "        list(d.glob('*.c'))\n"
                             "scan(RT, CORE)"),
        "l_kw_arg_call": ("def scan(**ds):\n"
                           "    for d in ds.values():\n"
                           "        list(d.glob('*.c'))\n"
                           "scan(a=RT, b=CORE)"),
        "l_defaults": ("def scan(ds=(RT, CORE)):\n"
                        "    for d in ds:\n"
                        "        list(d.glob('*.c'))\n"
                        "scan()"),
        "l_cond_fn": ("import sys\n"
                       "def pick():\n"
                       "    return [RT] if sys.argv else [CORE]\n"
                       "for d in pick():\n"
                       "    list(d.glob('*.c'))"),
        "l_generator_fn": ("def dirs():\n"
                            "    yield RT\n"
                            "    yield CORE\n"
                            "for d in dirs():\n"
                            "    list(d.glob('*.c'))"),
        "l_property": ("class C:\n"
                        "    @property\n"
                        "    def dirs(self):\n"
                        "        return (RT, CORE)\n"
                        "    def run(self):\n"
                        "        for d in self.dirs:\n"
                        "            list(d.glob('*.c'))"),
        "l_with_as": ("import contextlib\n"
                       "with contextlib.nullcontext([RT, CORE]) as L:\n"
                       "    for d in L:\n"
                       "        list(d.glob('*.c'))"),
        "l_lambda_default": ("scan = lambda ds=(RT, CORE): [list(d.glob('*.c')) for d in ds]\n"
                              "scan()"),
        "l_map_lambda": "list(map(lambda d: list(d.glob('*.c')), (RT, CORE)))",
        "l_map_method": "list(map(lambda d: d.glob('*.c'), [RT, CORE]))",
        "l_starmap": ("import itertools\n"
                       "list(itertools.starmap(lambda d, p: d.glob(p), [(RT, '*.c'), (CORE, '*.c')]))"),
        "l_partial": ("import functools\n"
                       "scan = functools.partial(lambda d, p: d.glob(p), RT)\n"
                       "scan('*.c')"),
        "l_while_pop": ("L = [RT, CORE]\n"
                         "while L:\n"
                         "    d = L.pop()\n"
                         "    list(d.glob('*.c'))"),
        "l_pop_index": ("L = [RT, CORE]\n"
                         "d = L.pop(0)\n"
                         "list(d.glob('*.c'))\n"
                         "e = L[0]\n"
                         "list(e.glob('*.c'))"),
        "l_subscript_loop": ("L = [RT, CORE]\n"
                              "for i in range(2):\n"
                              "    list(L[i].glob('*.c'))"),
        "l_subscript_neg": ("L = [RT, CORE]\n"
                             "list(L[-1].glob('*.c'))\n"
                             "list(L[0].glob('*.c'))"),
        "l_dict_subscript": ("D = {'a': RT, 'b': CORE}\n"
                              "for k in 'ab':\n"
                              "    list(D[k].glob('*.c'))"),
        "l_dict_get_call": ("D = {'a': RT, 'b': CORE}\n"
                             "list(D.get('a').glob('*.c'))\n"
                             "list(D['b'].glob('*.c'))"),
        "loop_literal_with_parameter": ("def scan(x):\n"
                                         "    for d in (RT, x):\n"
                                         "        list(d.glob('*.c'))\n"
                                         "scan(CORE)"),
        "loop_list_with_parameter": ("def scan(x):\n"
                                      "    F = [RT, x]\n"
                                      "    for d in F:\n"
                                      "        list(d.glob('*.c'))\n"
                                      "scan(CORE)"),
        "d_union_with_unknown_operand": ("A = {\"a\": RT, \"b\": CORE}\nD = A | other()\n"
                                         "for d in D.values():\n    list(d.glob('*.c'))"),
        "set_union_with_unknown_operand": ("S = {RT, CORE}\nS = S | set(other())\n"
                                           "for d in S:\n    list(d.glob('*.c'))"),
    }
    _IGNORED = {
        "temporary_folder": "def f(tmp):\n    t = Path(tmp)\n    return list((t / 'src' / 'rt').glob('*.c'))",
        "temporary_loop": "def f(tmp):\n    for n in ('rt', 'core'):\n        list((Path(tmp) / 'src' / n).glob('*.c'))",
        "docs": "list((ROOT / 'docs').glob('*.md'))",
        "root_pattern_without_folder": "list(ROOT.glob('*.md'))",
        "other_folder_loop": "for d in (ROOT / 'docs', ROOT / 'tools'):\n    list(d.glob('*.md'))",
        "path_from_a_listing": "for p in RT.glob('*.c'):\n    p.read_text()",
        "unrelated_name_in_another_function": ("def a():\n    d = RT\n    return list(d.glob('*.c'))\n"
                                                 "def b(d):\n    return list(d.glob('*.c'))\nb(None)"),
        "import_not_a_folder": "from tools.paths import LABEL\nlist(Path(LABEL).glob('*.c'))\nlist(LABEL.glob('*'))",
        "string_set_and_dict_unions": ("S = {\"a\"} | {\"b\"}\nD = {\"k\": \"v\"} | {\"j\": \"w\"}\n"
                                       "for n in S:\n    list((ROOT / 'docs').glob(n))"),
        "source_file_literal_not_a_folder": ("p = Path(\"src/rt/a.c\")\nlist((ROOT / 'docs').glob(str(p)))"),
        "same_name_in_two_functions_for_temporary_folders": (
            "def a(tmp):\n    d = Path(tmp) / 'x'\n    return list(d.glob('*'))\n"
            "def b(tmp):\n    d = Path(tmp) / 'y'\n    return list(d.glob('*'))"),
        "clean_attribute_set_in_setup": ("import tempfile\nclass T:\n    def setUp(self):\n        self.tmp = Path(tempfile.mkdtemp())\n    def run(self):\n        return list(self.tmp.glob('*'))"),
        "attribute_of_an_imported_module": ("import os\nlist(Path(os.environ['X']).glob('*'))\nimport tools.paths\nlist(Path(tools.paths.LABEL).glob('*'))"),
        "module_held_in_an_attribute": ("import tools.paths as P\nclass T:\n    def setUp(self):\n        self.p = P\n    def run(self):\n        return list(Path(self.p.LABEL).glob('*'))"),
        "declared_field_and_parameter": ("class C:\n    out: Path\n    def scan(self, out: Path):\n        return list(out.glob('*'))\nC().scan(Path('x'))"),
    }

    #: Binding forms the guard does not model; none may pass silently: each is followed to both folders or named.
    _UNKNOWN_BINDING_SHAPES = {
        "k_static_class_call": ("class T:\n"
                                "    @staticmethod\n"
                                "    def scan(d):\n"
                                "        return list(d.glob('*.c'))\n"
                                "T.scan(RT)\n"
                                "T.scan(CORE)"),
        "k_static_self_call": ("class T:\n"
                               "    @staticmethod\n"
                               "    def scan(d):\n"
                               "        return list(d.glob('*.c'))\n"
                               "    def run(self):\n"
                               "        self.scan(RT)\n"
                               "        self.scan(CORE)"),
        "k_import_alias_two_bindings": ("try:\n"
                                        "    from paths import RT as R\n"
                                        "except ImportError:\n"
                                        "    R = CORE\n"
                                        "list(R.glob('*.c'))"),
        "k_match_tuple_param": ("def scan(pair):\n"
                                "    match pair:\n"
                                "        case (a, b):\n"
                                "            list(a.glob('*.c'))\n"
                                "            list(b.glob('*.c'))\n"
                                "scan((RT, CORE))"),
        "k_match_star_param": ("def scan(pair):\n"
                               "    match pair:\n"
                               "        case [d, *rest]:\n"
                               "            list(d.glob('*.c'))\n"
                               "            for e in rest:\n"
                               "                list(e.glob('*.c'))\n"
                               "scan((RT, CORE))"),
        "k_match_mapping_param": ("def scan(m):\n"
                                  "    match m:\n"
                                  "        case {'d': d}:\n"
                                  "            list(d.glob('*.c'))\n"
                                  "scan({'d': RT})\n"
                                  "scan({'d': CORE})"),
        "k_match_as_param": ("def scan(x):\n"
                             "    match x:\n"
                             "        case _ as d:\n"
                             "            list(d.glob('*.c'))\n"
                             "scan(RT)\n"
                             "scan(CORE)"),
        "k_match_constant": ("F = (RT, CORE)\n"
                             "match F:\n"
                             "    case (a, b):\n"
                             "        list(a.glob('*.c'))\n"
                             "        list(b.glob('*.c'))"),
        "k_enum_iter": ("import enum\n"
                        "class Dirs(enum.Enum):\n"
                        "    A = RT\n"
                        "    B = CORE\n"
                        "for m in Dirs:\n"
                        "    list(m.value.glob('*.c'))"),
        "k_enum_member": ("import enum\n"
                          "class Dirs(enum.Enum):\n"
                          "    A = RT\n"
                          "    B = CORE\n"
                          "list(Dirs.A.value.glob('*.c'))\n"
                          "list(Dirs.B.value.glob('*.c'))"),
        "k_namedtuple": ("import collections\n"
                         "P = collections.namedtuple('P', 'a b')\n"
                         "p = P(RT, CORE)\n"
                         "list(p.a.glob('*.c'))\n"
                         "list(p.b.glob('*.c'))"),
        "k_simplenamespace": ("import types\n"
                              "n = types.SimpleNamespace(a=RT, b=CORE)\n"
                              "list(n.a.glob('*.c'))\n"
                              "list(n.b.glob('*.c'))"),
        "k_dataclass": ("import dataclasses\n"
                        "@dataclasses.dataclass\n"
                        "class P:\n"
                        "    a: object\n"
                        "    b: object\n"
                        "p = P(RT, CORE)\n"
                        "list(p.a.glob('*.c'))\n"
                        "list(p.b.glob('*.c'))"),
        "k_iter_class": ("class Dirs:\n"
                         "    def __iter__(self):\n"
                         "        return iter((RT, CORE))\n"
                         "for d in Dirs():\n"
                         "    list(d.glob('*.c'))"),
        "k_iter_class_yield": ("class Dirs:\n"
                               "    def __iter__(self):\n"
                               "        yield RT\n"
                               "        yield CORE\n"
                               "for d in Dirs():\n"
                               "    list(d.glob('*.c'))"),
        "k_attr_loop_target": ("class T:\n"
                               "    pass\n"
                               "t = T()\n"
                               "for t.d in (RT, CORE):\n"
                               "    list(t.d.glob('*.c'))"),
        "k_setdefault_append": ("D = {}\n"
                                "D.setdefault('k', [RT]).append(CORE)\n"
                                "for d in D['k']:\n"
                                "    list(d.glob('*.c'))"),
        "k_vars_values": ("class C:\n"
                          "    A = RT\n"
                          "    B = CORE\n"
                          "for d in vars(C).values():\n"
                          "    if hasattr(d, 'glob'):\n"
                          "        list(d.glob('*.c'))"),
        "k_getattr_computed": ("class C:\n"
                               "    A = RT\n"
                               "    B = CORE\n"
                               "for n in 'AB':\n"
                               "    list(getattr(C, n).glob('*.c'))"),
        "k_globals_loop": ("A = RT\n"
                           "B = CORE\n"
                           "for n in 'AB':\n"
                           "    list(globals()[n].glob('*.c'))"),
        "k_exec_alias": ("class T:\n"
                         "    pass\n"
                         "t = T()\n"
                         "setattr(t, 'd', RT)\n"
                         "list(t.d.glob('*.c'))"),
        "k_star_import_glob": ("from tools.nowhere import *\n"
                               "list(DIRS.glob('*.c'))"),
        "k_star_import_loop": ("from tools.nowhere import *\n"
                               "for d in DIRS:\n"
                               "    list(d.glob('*.c'))"),
        "k_slots_property_setter": ("class T:\n"
                                    "    @property\n"
                                    "    def d(self):\n"
                                    "        return self._d\n"
                                    "    @d.setter\n"
                                    "    def d(self, v):\n"
                                    "        self._d = v\n"
                                    "t = T()\n"
                                    "t.d = RT\n"
                                    "list(t.d.glob('*.c'))\n"
                                    "t.d = CORE\n"
                                    "list(t.d.glob('*.c'))"),
        "k_getattr_default": ("class T:\n"
                              "    pass\n"
                              "t = T()\n"
                              "t.a = RT\n"
                              "t.b = CORE\n"
                              "for n in ('a', 'b'):\n"
                              "    list(getattr(t, n).glob('*.c'))"),
        "k_dict_lookup_attr": ("t = type('T', (), {'a': RT, 'b': CORE})\n"
                               "list(t.a.glob('*.c'))\n"
                               "list(t.b.glob('*.c'))"),
        "k_type_call_fields": ("import typing\n"
                               "P = typing.NamedTuple('P', [('a', object), ('b', object)])\n"
                               "p = P(RT, CORE)\n"
                               "list(p.a.glob('*.c'))\n"
                               "list(p.b.glob('*.c'))"),
        "k_class_property_returns_dir": ("class T:\n"
                                         "    @property\n"
                                         "    def d(self):\n"
                                         "        return RT\n"
                                         "    @property\n"
                                         "    def e(self):\n"
                                         "        return CORE\n"
                                         "t = T()\n"
                                         "list(t.d.glob('*.c'))\n"
                                         "list(t.e.glob('*.c'))"),
        "k_call_result_method": ("class T:\n"
                                 "    def get(self):\n"
                                 "        return RT\n"
                                 "list(T().get().glob('*.c'))\n"
                                 "list(CORE.glob('*.c'))"),
        "k_del_and_rebind": ("X = RT\n"
                             "del X\n"
                             "X = CORE\n"
                             "list(X.glob('*.c'))\n"
                             "list(RT.glob('*.c'))"),
        "k_except_as_path": ("try:\n"
                             "    pass\n"
                             "except OSError as X:\n"
                             "    list(X.glob('*.c'))\n"
                             "list(RT.glob('*.c'))\n"
                             "list(CORE.glob('*.c'))"),
        "k_global_stmt_rebind": ("X = RT\n"
                                 "def f():\n"
                                 "    global X\n"
                                 "    X = CORE\n"
                                 "f()\n"
                                 "list(X.glob('*.c'))"),
        "k_nonlocal_rebind": ("def outer():\n"
                              "    X = RT\n"
                              "    def inner():\n"
                              "        nonlocal X\n"
                              "        X = CORE\n"
                              "    inner()\n"
                              "    return list(X.glob('*.c'))"),
        "k_type_param": ("def scan[T](d: T):\n"
                         "    return list(d.glob('*.c'))\n"
                         "scan(RT)\n"
                         "scan(CORE)"),
        "k_async_for_target": ("async def f(gen):\n"
                               "    async for d in gen:\n"
                               "        list(d.glob('*.c'))\n"
                               "async def agen():\n"
                               "    yield RT\n"
                               "    yield CORE\n"
                               "async def g():\n"
                               "    await f(agen())"),
        "k_walrus_in_match": ("F = (RT, CORE)\n"
                              "if (d := F[0]):\n"
                              "    list(d.glob('*.c'))\n"
                              "list(CORE.glob('*.c'))"),
        "k_dunder_getitem": ("class Dirs:\n"
                             "    def __getitem__(self, i):\n"
                             "        return (RT, CORE)[i]\n"
                             "for d in Dirs():\n"
                             "    list(d.glob('*.c'))"),
    }

    #: One step from the glob (review of #4146, round 7): the alias, loop literal or attribute the reviewer
    #: re-spelled each family with.  Each is followed to both folders or named, never silent.
    _ONE_STEP_SHAPES = {
        "one_match_sequence": ("def scan(pair):\n"
                               "    match pair:\n"
                               "        case [a, b]:\n"
                               "            for d in (a, b):\n"
                               "                list(d.glob('*.c'))\n"
                               "scan((RT, CORE))"),
        "one_match_module_const": ("F = (RT, CORE)\n"
                                   "match F:\n"
                                   "    case (a, b):\n"
                                   "        for d in (a, b):\n"
                                   "            list(d.glob('*.c'))"),
        "one_try_import_alias": ("try:\n"
                                 "    from paths import RT as R\n"
                                 "except ImportError:\n"
                                 "    R = CORE\n"
                                 "X = R\n"
                                 "list(X.glob('*.c'))"),
        "one_setdefault_list_append": ("D = {}\n"
                                       "D.setdefault('k', []).append(RT)\n"
                                       "D.setdefault('k', []).append(CORE)\n"
                                       "for d in D['k']:\n"
                                       "    list(d.glob('*.c'))"),
        "one_match_loop_literal": ("def scan(pair):\n"
                                   "    match pair:\n"
                                   "        case (a, b):\n"
                                   "            for d in (a, b):\n"
                                   "                list(d.glob('*.c'))\n"
                                   "scan((RT, CORE))"),
        "one_match_list_then_loop": ("def scan(pair):\n"
                                     "    match pair:\n"
                                     "        case (a, b):\n"
                                     "            L = [a, b]\n"
                                     "            for d in L:\n"
                                     "                list(d.glob('*.c'))\n"
                                     "scan((RT, CORE))"),
        "one_match_alias": ("def scan(pair):\n"
                            "    match pair:\n"
                            "        case (a, b):\n"
                            "            d = a\n"
                            "            list(d.glob('*.c'))\n"
                            "scan((RT, CORE))"),
        "one_import_loop_literal": ("try:\n"
                                    "    from paths import RT as R\n"
                                    "except ImportError:\n"
                                    "    R = CORE\n"
                                    "for d in (R,):\n"
                                    "    list(d.glob('*.c'))"),
        "one_import_alias": ("try:\n"
                             "    from paths import RT as R\n"
                             "except ImportError:\n"
                             "    R = CORE\n"
                             "X = R\n"
                             "list(X.glob('*.c'))"),
        "one_enum_loop_literal": ("import enum\n"
                                  "class Dirs(enum.Enum):\n"
                                  "    A = RT\n"
                                  "    B = CORE\n"
                                  "for d in (Dirs.A.value, Dirs.B.value):\n"
                                  "    list(d.glob('*.c'))"),
        "one_enum_alias": ("import enum\n"
                           "class Dirs(enum.Enum):\n"
                           "    A = RT\n"
                           "    B = CORE\n"
                           "X = Dirs.A.value\n"
                           "list(X.glob('*.c'))"),
        "one_namedtuple_loop_literal": ("import collections\n"
                                        "P = collections.namedtuple('P', 'a b')\n"
                                        "p = P(RT, CORE)\n"
                                        "for d in (p.a, p.b):\n"
                                        "    list(d.glob('*.c'))"),
        "one_namedtuple_alias": ("import collections\n"
                                 "P = collections.namedtuple('P', 'a b')\n"
                                 "p = P(RT, CORE)\n"
                                 "X = p.a\n"
                                 "list(X.glob('*.c'))"),
        "one_simplenamespace_loop_literal": ("import types\n"
                                             "NS = types.SimpleNamespace(a=RT, b=CORE)\n"
                                             "for d in [NS.a, NS.b]:\n"
                                             "    list(d.glob('*.c'))"),
        "one_dataclass_loop_literal": ("import dataclasses\n"
                                       "@dataclasses.dataclass\n"
                                       "class P:\n"
                                       "    a: object\n"
                                       "    b: object\n"
                                       "p = P(RT, CORE)\n"
                                       "for d in (p.a, p.b):\n"
                                       "    list(d.glob('*.c'))"),
        "one_getattr_alias": ("class C:\n"
                              "    a = RT\n"
                              "    b = CORE\n"
                              "for n in ('a', 'b'):\n"
                              "    X = getattr(C, n)\n"
                              "    list(X.glob('*.c'))"),
        "one_vars_list_loop": ("class C:\n"
                               "    a = RT\n"
                               "    b = CORE\n"
                               "L = list(vars(C).values())\n"
                               "for d in L:\n"
                               "    list(d.glob('*.c'))"),
        "one_attribute_target_alias": ("import types\n"
                                       "t = types.SimpleNamespace()\n"
                                       "for t.d in (RT, CORE):\n"
                                       "    X = t.d\n"
                                       "    list(X.glob('*.c'))"),
        "one_setdefault_subscript_loop": ("D = {}\n"
                                          "D.setdefault('k', []).append(RT)\n"
                                          "D.setdefault('k', []).append(CORE)\n"
                                          "for d in D['k']:\n"
                                          "    list(d.glob('*.c'))"),
        "one_setdefault_list_then_loop": ("D = {}\n"
                                          "D.setdefault('k', []).append(RT)\n"
                                          "D.setdefault('k', []).append(CORE)\n"
                                          "L = D['k']\n"
                                          "for d in L:\n"
                                          "    list(d.glob('*.c'))"),
        "one_return_of_a_match_capture": ("def pick(pair):\n"
                                          "    match pair:\n"
                                          "        case (a, b):\n"
                                          "            return a\n"
                                          "X = pick((RT, CORE))\n"
                                          "list(X.glob('*.c'))"),
        "one_method_return_of_a_match_capture": ("class P:\n"
                                                 "    def pick(self, pair):\n"
                                                 "        match pair:\n"
                                                 "            case (a, b):\n"
                                                 "                return a\n"
                                                 "X = P().pick((RT, CORE))\n"
                                                 "list(X.glob('*.c'))"),
        "one_reflection_alias": ("class C:\n"
                                 "    a = RT\n"
                                 "    b = CORE\n"
                                 "g = getattr\n"
                                 "for n in ('a', 'b'):\n"
                                 "    X = g(C, n)\n"
                                 "    list(X.glob('*.c'))"),
        "one_return_of_a_capture_of_a_constant": ("PAIR = (RT, CORE)\n"
                                                  "def pick():\n"
                                                  "    match PAIR:\n"
                                                  "        case (a, b):\n"
                                                  "            return a\n"
                                                  "X = pick()\n"
                                                  "list(X.glob('*.c'))"),
        "one_method_return_of_a_capture_of_a_constant": ("PAIR = (RT, CORE)\n"
                                                         "class P:\n"
                                                         "    def pick(self):\n"
                                                         "        match PAIR:\n"
                                                         "            case (a, b):\n"
                                                         "                return a\n"
                                                         "X = P().pick()\n"
                                                         "list(X.glob('*.c'))"),
        "one_reflection_alias_of_an_instance": ("class C:\n"
                                                "    pass\n"
                                                "c = C()\n"
                                                "c.a = RT\n"
                                                "c.b = CORE\n"
                                                "g = getattr\n"
                                                "for n in ('a', 'b'):\n"
                                                "    X = g(c, n)\n"
                                                "    list(X.glob('*.c'))"),
        "one_holder_module_and_namespace": ("import types\n"
                                            "import paths\n"
                                            "class H:\n"
                                            "    def first(self):\n"
                                            "        self.m = paths\n"
                                            "    def second(self):\n"
                                            "        self.m = types.SimpleNamespace(D=CORE)\n"
                                            "    def read(self):\n"
                                            "        list(self.m.D.glob('*.c'))"),
    }

    def _shape_modules(self) -> dict[str, str]:
        header = dedent(self._SHAPES_HEADER)
        return {f"test_{name}.py": header + text + "\n"
                for table in (self._FOLLOWED, self._REPORTED, self._IGNORED) for name, text in table.items()}

    def _shape_root(self, tmp: str) -> Path:
        helper = """\
            from pathlib import Path
            ROOT = Path(__file__).resolve().parent.parent
            RT = ROOT / "src" / "rt"
            SORTED = sorted((RT, ROOT / "src" / "core"))
            LABEL = "label"
            """
        return self._fake_root(tmp, ("src/rt", "src/core"), {**self._shape_modules(), "paths.py": helper})

    def test_each_tree_reader_shape_is_followed_or_reported_and_none_passes_silently(self) -> None:
        """Every shape of a loop, a module constant and an alias the guard claims (#3934) is followed to its
        folders or named by ``tree_reader_unfollowed``; a read of a temporary folder or of the docs is neither."""
        with tempfile.TemporaryDirectory() as tmp:
            root = self._shape_root(tmp)
            found = contrib_check.tree_reading_modules(root, {})
            unfollowed = contrib_check.tree_reader_unfollowed(root, {})
            problems = contrib_check.tree_reader_drift(root, {"src/": tuple(found)}, {}, {})
            for name, text in self._FOLLOWED.items():
                module = f"tools.test_{name}"
                with self.subTest(followed=name):
                    self.assertEqual({folder for folder, _pattern, _recursive in found.get(module, ())},
                                     {"src/rt", "src/core"}, text)
                    self.assertNotIn(module, unfollowed)
            for name, text in self._REPORTED.items():
                module = f"tools.test_{name}"
                with self.subTest(reported=name):
                    self.assertIn(module, unfollowed, text)
                    self.assertTrue(
                        any(problem.startswith(module + ": line ") and "the guard cannot follow this read" in problem
                            for problem in problems), text)
            for name, text in self._IGNORED.items():
                module = f"tools.test_{name}"
                with self.subTest(ignored=name):
                    self.assertNotIn(module, unfollowed, text)
                    self.assertFalse(any(problem.startswith(module + ":") for problem in problems), text)

    def test_a_binding_form_the_guard_does_not_model_is_never_silently_unfollowed(self) -> None:
        """The fail-closed default (review of #4146, round 5): a glob whose owner is bound by a form the guard
        does not model, or read through an attribute nothing binds, is named by ``tree_reader_unfollowed``."""
        header = dedent(self._SHAPES_HEADER)
        shapes = {**self._UNKNOWN_BINDING_SHAPES, **self._ONE_STEP_SHAPES}
        modules = {f"test_{name}.py": header + text + "\n" for name, text in shapes.items()}
        with tempfile.TemporaryDirectory() as tmp:
            root = self._fake_root(tmp, ("src/rt", "src/core"), modules)
            found = contrib_check.tree_reading_modules(root, {})
            unfollowed = contrib_check.tree_reader_unfollowed(root, {})
            for name, text in shapes.items():
                module = f"tools.test_{name}"
                with self.subTest(shape=name):
                    followed = {folder for folder, _pattern, _recursive in found.get(module, ())}
                    self.assertTrue(module in unfollowed or followed == {"src/rt", "src/core"}, text)

    #: Rows whose glob owner is not the folder (``Path.glob(RT, ...)`` reads the folder from an argument), so an
    #: alias of the owner is an alias of ``Path``, not of a folder.
    _NOT_AN_OWNER = frozenset({"unbound_method"})

    def test_a_one_step_respelling_of_a_followed_row_is_followed_or_named_never_silent(self) -> None:
        """The invariant (review of #4146, round 7): a glob is followed only when every step behind its owner is
        a form the guard models, so an alias, a loop over a literal list, a parameter, a tuple-unpack, a walrus
        or an attribute hop in front of a followed glob keeps its folders or is named, and never passes."""
        header = dedent(self._SHAPES_HEADER)
        modules: dict[str, str] = {}
        for name, text in {**self._FOLLOWED, **self._UNKNOWN_BINDING_SHAPES, **self._ONE_STEP_SHAPES}.items():
            if name in self._NOT_AN_OWNER:
                continue
            for how in _RESPELLINGS:
                modules[f"test_{name}__{how}.py"] = _respell_glob_owner(header + text + "\n", how)
        self.assertGreater(len(modules), 600)
        with tempfile.TemporaryDirectory() as tmp:
            helper = ('from pathlib import Path\n'
                      'ROOT = Path(__file__).resolve().parent.parent\n'
                      'RT = ROOT / "src" / "rt"\n'
                      'SORTED = sorted((RT, ROOT / "src" / "core"))\n'
                      'LABEL = "label"\n')
            root = self._fake_root(tmp, ("src/rt", "src/core"), {**modules, "paths.py": helper})
            found = contrib_check.tree_reading_modules(root, {})
            unfollowed = contrib_check.tree_reader_unfollowed(root, {})
            for filename, text in modules.items():
                module = "tools." + filename[:-3]
                with self.subTest(shape=module):
                    followed = {folder for folder, _pattern, _recursive in found.get(module, ())}
                    self.assertTrue(module in unfollowed or followed == {"src/rt", "src/core"}, text)

    def test_an_expression_form_the_guard_does_not_list_is_never_trusted(self) -> None:
        """The resolver's fallthrough (review of #4146, round 7): an expression node type it does not list is
        reported by name, so a form added to the language or missed in the list can never pass as fine."""
        class Unlisted(ast.expr):
            _fields = ()

        facts = contrib_check._module_facts(ast.parse("RT = 1\n"), Path.cwd())
        reason, _keys = facts._expression_facts(ast.List(elts=[Unlisted()], ctx=ast.Load()))
        self.assertIsNotNone(reason)
        self.assertIn("Unlisted", reason or "")
        reason, keys = facts._expression_facts(ast.List(elts=[ast.Constant(value=1)], ctx=ast.Load()))
        self.assertEqual((reason, keys), (None, set()))

    def test_a_module_that_declares_its_scans_is_not_reported_for_what_the_guard_cannot_follow(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._shape_root(tmp)
            self.assertIn("tools.test_function_result", contrib_check.tree_reader_unfollowed(root, {}))
            declared = {"tools.test_function_result": ((("src/rt", "*.c", False),), "folders() returns both")}
            self.assertNotIn("tools.test_function_result", contrib_check.tree_reader_unfollowed(root, declared))

    def test_a_tools_helper_that_holds_a_folder_the_guard_cannot_follow_is_reported_for_its_importers(self) -> None:
        helper = """\
            from pathlib import Path
            ROOT = Path(__file__).resolve().parent.parent
            def folders():
                return (ROOT / "src" / "rt", ROOT / "src" / "core")
            def listing():
                for d in folders():
                    yield from d.glob("*.c")
            """
        user = "import helper\n"
        with tempfile.TemporaryDirectory() as tmp:
            root = self._fake_root(tmp, ("src/rt", "src/core"), {"helper.py": helper, "test_user.py": user,
                                                                   "test_other.py": "import os\n"})
            self.assertEqual(sorted(contrib_check.tree_reader_unfollowed(root, {})), ["tools.test_user"])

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
        declared = {name: ((("src", "*", True),), "tree_sources() rglobs each scope its caller passes")}
        with tempfile.TemporaryDirectory() as tmp:
            root = self._fake_root(tmp, ("src/player",), {"test_seam.py": seam})
            self.assertEqual(contrib_check.tree_reading_modules(root), {})
            self.assertEqual(contrib_check.tree_reading_modules(root, declared), {name: frozenset({("src", "*", True)})})
            [unlisted] = contrib_check.tree_reader_drift(root, {}, {}, declared)
            self.assertIn(f"{name} reads src (rglob '*')", unlisted)
            self.assertIn(f"{name} lists src/zz_sub/zz_drift (('src', '*', True)); no TREE_READER_TESTS key selects it there",
                          contrib_check.tree_reader_drift(root, {"src/*": (name,)}, {}, declared))
            self.assertEqual(contrib_check.tree_reader_drift(root, {"src/": (name,)}, {}, declared), [])
            gone = {"tools.test_gone": declared[name]}
            self.assertEqual(contrib_check.tree_reader_drift(root, {}, {}, gone),
                             ["tools.test_gone has TREE_READER_DECLARED_SCANS but no longer globs a folder"])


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

    def run_with(self, modules: list[str], other_seconds: float) -> tuple[list[contrib_check.Gate], str, float]:
        gate = contrib_check.Gate("x", contrib_check.PASS)
        events: list[str] = []

        def slow_unit(selected: list[str], classes: object = None) -> contrib_check.Gate:
            events.append("unit-start")
            time.sleep(other_seconds)
            events.append("unit-end")
            return contrib_check.Gate("python-unittest", contrib_check.PASS)

        def slow_publication() -> tuple[contrib_check.Gate, contrib_check.Gate]:
            events.append("publication-start")
            time.sleep(other_seconds)
            events.append("publication-end")
            return contrib_check.Gate("publication-policy", contrib_check.PASS), \
                contrib_check.Gate("publication-safety", contrib_check.PASS)

        selection = {module: None for module in modules}
        output = io.StringIO()
        started = time.monotonic()
        with mock.patch.object(contrib_check, "changed_paths", return_value=["tools/demo.py"]), \
                mock.patch.object(contrib_check, "python_test_selection", return_value=selection), \
                mock.patch.object(contrib_check, "ruff_gate", return_value=gate), \
                mock.patch.object(contrib_check, "unit_gate", side_effect=slow_unit), \
                mock.patch.object(contrib_check, "c_gate", return_value=gate), \
                mock.patch.object(contrib_check, "markdown_gate", return_value=gate), \
                mock.patch.object(contrib_check, "docs_gate", return_value=gate), \
                mock.patch.object(contrib_check, "purity_gate", return_value=gate), \
                mock.patch.object(contrib_check, "publication_gate", side_effect=slow_publication), \
                redirect_stdout(output):
            gates = contrib_check.run("origin/main")
        elapsed = time.monotonic() - started
        self.assertEqual([g.name for g in gates][1], "python-unittest")
        self.assertEqual([g.name for g in gates][-2:], ["publication-policy", "publication-safety"])
        return gates, output.getvalue() + " ".join(events), elapsed

    def test_independent_gates_run_alongside_the_python_step(self) -> None:
        _gates, text, elapsed = self.run_with(["tools.test_ci_paths"], 2.0)
        self.assertIn("the other gates run alongside the Python step", text)
        self.assertLess(elapsed, 3.5, text)

    def test_a_module_that_edits_tracked_files_runs_before_the_other_gates(self) -> None:
        data = contrib_check.ci_test_shards.load_weight_data()
        self.assertTrue(data.separate, "the weights name no module that edits tracked files")
        editor = f"tools.{sorted(data.separate[0])[0]}"
        _gates, text, elapsed = self.run_with(["tools.test_ci_paths", editor], 1.0)
        self.assertIn(f"the other gates run after the Python step: {editor} edit(s) tracked files", text)
        self.assertIn("unit-end publication-start", text)
        self.assertGreaterEqual(elapsed, 2.0)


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
        # Two parallel test lanes leave room for one gate.
        _gates, text, gate_peak, all_peak = self.run_gates(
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

    def test_a_timeout_is_a_failure_not_a_skip(self) -> None:
        with mock.patch.object(
            contrib_check.subprocess, "run",
            side_effect=subprocess.TimeoutExpired(cmd="ruff", timeout=1),
        ):
            gate = contrib_check.ruff_gate(["tools/a.py"])
        self.assertEqual(gate.status, contrib_check.FAIL)
        self.assertIn("timed out", gate.detail)


class TestUnittestFailureReporting(unittest.TestCase):
    def invoke(self, modules: dict[str, str]) -> tuple[int, str]:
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
        import sys
        import threading
        import time

        sys.path.insert(0, sys.argv[1])
        import contrib_check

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

    def test_default_is_one_process_for_the_shared_checkout(self) -> None:
        with mock.patch.dict(os.environ):
            os.environ.pop(contrib_check.UNIT_JOBS_ENV, None)
            self.assertEqual(contrib_check._unit_jobs(), 1)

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
                 "test_portability_inventory", "test_psp_oracle", "test_native_host_backends")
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

    def test_a_split_module_weighs_the_sum_of_its_class_weights(self) -> None:
        """#3374 review: ``test_production_smoke`` is listed under ``split`` and has only
        ``MODULE.CLASS`` weights.  Failing before: the gate looked up a module-level weight, found
        none and used the 0.5 s default, so the module's limit fell from 6 times its measured
        seconds to the 1800 s floor, and the lane planner packed it as a 0.5 s module."""
        data = contrib_check.ci_test_shards.load_weight_data()
        self.assertIn("test_production_smoke", data.split)
        measured = sum(seconds for unit, seconds in data.weights.items()
                       if unit.startswith("test_production_smoke."))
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
        "tests/native/videocodec_selftest.c",
        "tests/native/hle_thread_selftest.c",
        "tests/native/sched_selftest.c",
        "src/player/ui/player_ui_nk.c",
        "src/player/ui/scr_title.c",
        "tests/native/test_player_screens.c",
        "src/rt/gpu_sdl3vk/ge_gpu.c",
        "tests/fixtures/cosim/cosim_selftest.c",
        "tests/native/texrepl_selftest.c",
        "src/rt/ge_vram_cli.c",
        "src/rt/h264_ffmpeg_sub/nk_h264_api.c",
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
