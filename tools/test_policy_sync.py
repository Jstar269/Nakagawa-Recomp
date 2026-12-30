# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Offline tests for the mismatch report of tools/policy_sync.py."""

import contextlib
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))

import policy_sync  # noqa: E402
from nk_core.git_isolation import run_git  # noqa: E402

POLICY = {
    "name": "synthetic",
    "profile_version": "1.0.0",
    "min_tool_version": "1.0.0",
    "build_mode": "public-source",
    "default_disposition": "REJECT",
    "exclude_prefixes": [],
    "exclude_globs": [],
    "exclude_paths": [],
    "include_paths": ["docs/a.md", "tools/b.py"],
}


def merge_from_main(test: unittest.TestCase, repo: Path, *, topic: dict[str, bytes] | None = None) -> None:
    """Commit the additions on main, then resolve a conflict on an old branch without committing."""
    def git(*args: str) -> None:
        run_git(args, cwd=repo, check=True, capture_output=True)

    conflict = repo / "docs/a.md"
    conflict.parent.mkdir(exist_ok=True)
    conflict.write_bytes(b"main\n")
    git("add", "-A")
    git("commit", "-qm", "admit on main")
    git("update-ref", "refs/remotes/origin/main", "HEAD")
    git("checkout", "-qb", "topic", "HEAD^")
    conflict.parent.mkdir(exist_ok=True)
    conflict.write_bytes(b"topic\n")
    for path, data in (topic or {}).items():
        (repo / path).write_bytes(data)
    git("add", "-A")
    git("commit", "-qm", "topic")
    merge = run_git(["merge", "origin/main"], cwd=repo, capture_output=True)
    test.assertEqual(merge.returncode, 1, merge.stderr)
    test.assertIn(b"<<<<<<<", conflict.read_bytes())
    conflict.write_bytes(b"resolved\n")
    git("add", "docs/a.md")


class PolicySyncTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.policy = Path(tmp.name) / "policy.json"
        self.policy.write_text(json.dumps(POLICY), encoding="utf-8")
        # A hosted runner switches --admission-pending-base off; these tests choose the environment themselves.
        environ = patch.dict(os.environ)
        environ.start()
        self.addCleanup(environ.stop)
        os.environ.pop("GITHUB_ACTIONS", None)

    def run_sync(self, tracked, *args):
        out, err = io.StringIO(), io.StringIO()
        with patch.object(policy_sync, "tracked_paths", return_value=tracked), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = policy_sync.main(["--policy", str(self.policy), *args])
        return rc, out.getvalue(), err.getvalue()

    def test_in_sync_copy_passes(self):
        rc, out, _ = self.run_sync(["docs/a.md", "tools/b.py"])
        self.assertEqual(rc, 0)
        self.assertIn("policy sync: OK", out)

    def test_deliberate_mismatch_names_the_file(self):
        rc, out, err = self.run_sync(["docs/a.md", "tools/new_unlisted.py"])
        self.assertEqual(rc, 1)
        self.assertIn("unclassified: tools/new_unlisted.py", out)
        self.assertNotIn("docs/a.md", out)
        self.assertIn("include_paths", err)

    def test_high_risk_mismatch_is_flagged_and_apply_refused(self):
        before = self.policy.read_text(encoding="utf-8")
        rc, out, err = self.run_sync(["docs/a.md", "src/secret_key.c"], "--apply")
        self.assertEqual(rc, 1)
        self.assertIn("HIGH RISK", out)
        self.assertIn("src/secret_key.c", out)
        self.assertIn("refusing --apply", err)
        self.assertEqual(self.policy.read_text(encoding="utf-8"), before)

    def test_apply_adds_routine_path_only_to_the_copy(self):
        rc, out, _ = self.run_sync(["docs/a.md", "tools/c.py"], "--apply")
        self.assertEqual(rc, 0)
        self.assertIn("added 1 path(s)", out)
        added = json.loads(self.policy.read_text(encoding="utf-8"))["include_paths"]
        self.assertIn("tools/c.py", added)
        self.assertEqual(self.run_sync(["docs/a.md", "tools/c.py"])[0], 0)

    def test_every_tracked_name_reaches_the_check(self):
        """A name with a space, a non-ASCII name and a file deleted from disk are all checked."""
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            names = ["docs/a.md", "docs/my notes.md", "tools/résumé.py", "tools/gone.py"]
            for name in names:
                (repo / name).parent.mkdir(parents=True, exist_ok=True)
                (repo / name).write_text("x\n", encoding="utf-8")
            subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
            subprocess.run(["git", "-c", "core.quotepath=true", "add", "--", *names], cwd=repo, check=True)
            (repo / "tools/gone.py").unlink()
            self.assertEqual(sorted(policy_sync.tracked_paths(repo)), sorted(names))

            out, err = io.StringIO(), io.StringIO()
            with patch.object(policy_sync, "ROOT", repo), \
                    contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                rc = policy_sync.main(["--policy", str(self.policy)])
        self.assertEqual(rc, 1)
        self.assertNotIn("policy sync: OK", out.getvalue())
        for name in names[1:]:
            self.assertIn(f"unclassified: {name}", out.getvalue())

    def test_a_path_the_branch_adds_awaits_admission_and_passes(self):
        """``--admission-pending-base``, the local hooks' option (owner decision 2026-12-01, rules relief).

        Failing-before: the hooks refused a branch whose only unclassified path was one it adds, so a pull
        request could not be opened before the maintainer's admission. A high-risk name, a path the base
        already carries and a base that cannot be read still fail.
        """
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)

            def git(*args):
                return subprocess.run(
                    ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                    cwd=repo, check=True, capture_output=True, text=True).stdout.strip()

            def add(*names):
                for name in names:
                    (repo / name).parent.mkdir(parents=True, exist_ok=True)
                    (repo / name).write_text("x\n", encoding="utf-8")
                git("add", "--", *names)

            def sync(*args):
                out, err = io.StringIO(), io.StringIO()
                with patch.object(policy_sync, "ROOT", repo), \
                        contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                    rc = policy_sync.main(["--policy", str(self.policy), *args])
                return rc, out.getvalue() + err.getvalue()

            git("init", "-q")
            add("docs/a.md", "tools/b.py")
            git("commit", "-qm", "base")
            base = git("rev-parse", "HEAD")

            add("tools/new_tool.py", "docs/new page.md")
            self.assertEqual(sync()[0], 1)
            rc, text = sync("--admission-pending-base", base)
            self.assertEqual(rc, 0, text)
            for name in ("tools/new_tool.py", "docs/new page.md"):
                self.assertIn(f"ADMISSION_PENDING (warning): {name}: new on this branch", text)

            for ref in ("refs/heads/no-such-branch", "-x", ""):
                with self.subTest(ref=ref):
                    rc, text = sync(f"--admission-pending-base={ref}")
                    self.assertEqual(rc, 1, text)
                    self.assertIn("every unclassified path stays a failure", text)
                    self.assertNotIn("ADMISSION_PENDING", text)

            add("src/secret_key.c")
            rc, text = sync("--admission-pending-base", base)
            self.assertEqual(rc, 1, text)
            self.assertIn("HIGH RISK - hand-edit required): src/secret_key.c", text)
            self.assertNotIn("ADMISSION_PENDING", text)
            git("rm", "-q", "--cached", "--", "src/secret_key.c")

            add("docs/old.md")
            git("commit", "-qm", "an unclassified path on the base", "--", "docs/old.md")
            rc, text = sync("--admission-pending-base", git("rev-parse", "HEAD"))
            self.assertEqual(rc, 1, text)
            self.assertIn("unclassified: docs/old.md", text)
            self.assertNotIn("ADMISSION_PENDING", text)

    def test_merge_cannot_drop_the_policy_entry_of_an_incoming_file(self):
        repo = self.policy.parent / "repo"
        repo.mkdir()
        run_git(["init", "-q"], cwd=repo, check=True)
        run_git(["commit", "--allow-empty", "-qm", "base"], cwd=repo, check=True)
        (repo / "incoming.md").write_bytes(b"from main\n")
        policy = repo / "policy.json"
        included = [*POLICY["include_paths"], "policy.json"]
        policy.write_text(json.dumps(dict(POLICY, include_paths=[*included, "incoming.md"])), encoding="utf-8")
        merge_from_main(self, repo)
        args = ["--policy", str(policy), "--admission-pending-base", "origin/main"]
        out = io.StringIO()
        with patch.object(policy_sync, "ROOT", repo), contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            self.assertEqual(policy_sync.main(args), 0)
            policy.write_text(json.dumps(dict(POLICY, include_paths=included)), encoding="utf-8")
            run_git(["add", "policy.json"], cwd=repo, check=True)
            rc = policy_sync.main(args)
        self.assertEqual(rc, 1, out.getvalue())
        self.assertIn("unclassified: incoming.md", out.getvalue())
        self.assertNotIn("ADMISSION_PENDING", out.getvalue())

    def test_a_hosted_runner_ignores_the_admission_pending_base(self):
        """The hosted hygiene job runs the same hook entry, ``--admission-pending-base origin/main`` included.

        Failing-before: with ``GITHUB_ACTIONS=true`` the option still turned a new unadmitted path into a
        warning, so a required hosted check passed a pull request that adds one.
        """
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)

            def git(*args):
                return subprocess.run(
                    ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                    cwd=repo, check=True, capture_output=True, text=True).stdout.strip()

            for name in ("docs/a.md", "tools/b.py", "tools/new_tool.py"):
                (repo / name).parent.mkdir(parents=True, exist_ok=True)
                (repo / name).write_text("x\n", encoding="utf-8")
            git("init", "-q")
            git("add", "--", "docs/a.md", "tools/b.py")
            git("commit", "-qm", "base")
            base = git("rev-parse", "HEAD")
            git("add", "--", "tools/new_tool.py")

            for value, expected in (("true", 1), ("TRUE", 1), ("false", 0), (None, 0)):
                with self.subTest(GITHUB_ACTIONS=value):
                    if value is None:
                        os.environ.pop("GITHUB_ACTIONS", None)
                    else:
                        os.environ["GITHUB_ACTIONS"] = value
                    out, err = io.StringIO(), io.StringIO()
                    with patch.object(policy_sync, "ROOT", repo), \
                            contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                        rc = policy_sync.main(["--policy", str(self.policy), "--admission-pending-base", base])
                    text = out.getvalue() + err.getvalue()
                    self.assertEqual(rc, expected, text)
                    if expected:
                        self.assertIn("ignored on a hosted runner (GITHUB_ACTIONS=true)", text)
                        self.assertIn("unclassified: tools/new_tool.py", text)
                        self.assertNotIn("ADMISSION_PENDING", text)
                    else:
                        self.assertIn("ADMISSION_PENDING (warning): tools/new_tool.py", text)

    def test_is_high_risk_classes(self):
        for path in ("assets/font/x.txt", "a/b.pgf", "x/kirk.c", "oracle/n.txt"):
            self.assertTrue(policy_sync.is_high_risk(path), path)
        self.assertFalse(policy_sync.is_high_risk("tools/test_x.py"))


if __name__ == "__main__":
    unittest.main()
