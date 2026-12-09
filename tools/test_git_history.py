# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Offline history fixtures and regressions for tests that read real Git objects.

Only tests import this module. Its repositories and history are source-authored
synthetic inputs; no public or private historical content is copied into them.
"""

from __future__ import annotations

from collections.abc import Iterator, Sequence
from contextlib import contextmanager
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from nk_core.git_isolation import run_git  # noqa: E402


@contextmanager
def offline_git() -> Iterator[None]:
    """Keep direct Git reads and production helpers called by a test offline."""
    # Only file transport is needed by the synthetic/local authority clones.
    # Refusing network protocols also protects hosts whose older Git does not
    # recognize GIT_NO_LAZY_FETCH; no older-version support is inferred from it.
    with mock.patch.dict(os.environ, {"GIT_NO_LAZY_FETCH": "1", "GIT_ALLOW_PROTOCOL": "file"}):
        yield


def require_local_history(
    repo: Path,
    revisions: Sequence[str],
    *,
    label: str,
    hosted_required: bool = True,
    recursive: bool = True,
    walk: bool = False,
    ranges: Sequence[str] = (),
) -> None:
    """Preflight the objects a history test will read, without fetching them.

    Missing objects and ancestry hidden by a shallow boundary are the only
    reasons for a local SKIP.
    Other Git errors propagate; semantic failures in the tested tool never enter
    this helper. Hosted jobs that promise the history fail when it is incomplete.
    ``ranges`` checks commit ancestry without requiring unrelated older trees.
    With ``recursive=False``, only the named objects themselves are required.
    """
    if not revisions:
        raise ValueError("a history check must name its required revisions")

    def missing(objects: Sequence[str], *, detail: str = "required local objects") -> None:
        if not objects:
            return
        reason = (
            f"LOCAL_GIT_HISTORY_MISSING: {label}: {detail} "
            f"{', '.join(objects[:3])} (revisions {', '.join(revisions)}). "
            "Tests do not fetch Git history. Use a full clone without --filter or --depth, "
            "and obtain the named historical revisions before running tests."
        )
        if hosted_required and os.environ.get("GITHUB_ACTIONS") == "true":
            raise AssertionError(reason + " The hosted checkout must supply this history.")
        raise unittest.SkipTest(reason)

    with offline_git():
        checked = run_git(
            ["cat-file", "--batch-check=%(objectname) %(objecttype)"], cwd=repo,
            input="".join(revision + "\n" for revision in revisions),
            capture_output=True, text=True, check=True,
        )
        lines = checked.stdout.splitlines()
        if len(lines) != len(revisions) or checked.stderr:
            raise RuntimeError(f"could not inspect local Git objects: {checked.stderr}")
        missing([line.removesuffix(" missing") for line in lines if line.endswith(" missing")])
        object_ids = []
        for line in lines:
            oid, kind = line.split()
            if kind not in {"commit", "tree", "blob", "tag"}:
                raise RuntimeError(f"unexpected Git object header: {line}")
            object_ids.append(oid)
        if not recursive:
            return
        arguments = ["rev-list", "--objects", "--no-object-names", "--missing=print"]
        if not walk:
            arguments.append("--no-walk")
        objects = run_git([*arguments, *object_ids, "--"], cwd=repo, capture_output=True, text=True, check=True)
        if objects.stderr:
            raise RuntimeError(f"could not traverse local Git objects: {objects.stderr}")
        missing([line[1:] for line in objects.stdout.splitlines() if line.startswith("?")])

        def incomplete_shallows(visited: Sequence[str]) -> list[str]:
            shallow = run_git(["rev-parse", "--git-path", "shallow"], cwd=repo,
                              capture_output=True, text=True, check=True)
            if shallow.stderr:
                raise RuntimeError(f"could not locate shallow Git history: {shallow.stderr}")
            shallow_path = Path(shallow.stdout.strip())
            if not shallow_path.is_absolute():
                shallow_path = repo / shallow_path
            try:
                boundaries = set(shallow_path.read_text(encoding="ascii").splitlines())
            except FileNotFoundError:
                boundaries = set()
            relevant = boundaries.intersection(visited)
            incomplete = []
            for oid in sorted(relevant):
                # Read the stored header: revision walking intentionally hides
                # parents at a shallow boundary. An actual root has no hidden
                # ancestry, even if a shallow file happens to name it.
                commit = run_git(["cat-file", "commit", oid], cwd=repo, capture_output=True, check=True)
                if commit.stderr:
                    raise RuntimeError("could not inspect a shallow Git commit")
                header = commit.stdout.split(b"\n\n", 1)[0]
                if any(line.startswith(b"parent ") for line in header.splitlines()):
                    incomplete.append(oid)
            return incomplete

        if walk:
            missing(incomplete_shallows(objects.stdout.splitlines()), detail="shallow ancestry ends at")
        for history_range in ranges:
            ancestors = run_git(
                ["rev-list", "--missing=print", history_range, "--"],
                cwd=repo, capture_output=True, text=True, check=True,
            )
            if ancestors.stderr:
                raise RuntimeError(f"could not traverse local Git ancestry: {ancestors.stderr}")
            missing([line[1:] for line in ancestors.stdout.splitlines() if line.startswith("?")])
            # A boundary at the base is sufficient; one between the endpoints
            # can hide required ancestry. Complete unrelated histories remain
            # semantic results for the verifier, not missing-history skips.
            relevant = incomplete_shallows(ancestors.stdout.splitlines())
            if relevant:
                base, candidate = history_range.split("..")
                ancestry = run_git(["merge-base", "--is-ancestor", base, candidate], cwd=repo,
                                   capture_output=True, text=True, check=False)
                if ancestry.returncode == 1:
                    missing(relevant, detail="shallow ancestry ends at")
                ancestry.check_returncode()


class HistoryFixtureTests(unittest.TestCase):
    """Missing promised objects must be diagnosed before the historical verifier runs."""

    def setUp(self) -> None:
        self.enterContext(mock.patch.dict(os.environ, {"GIT_NO_LAZY_FETCH": "1", "GITHUB_ACTIONS": "false"}))
        self.repo = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="nk-history-test-")))
        self.git("init", "--quiet", "--initial-branch=main")
        self.commits: list[str] = []
        for name in ("base", "middle", "candidate"):
            for path, content in {
                "assets/public_provenance_ledger.json": json.dumps({"entries": [], "fixture": name}),
                "src/fixture.txt": name,
                "docs/RELEASE_NOTES_v0.0.0.md": "Synthetic release notes: " + name,
            }.items():
                target = self.repo / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(content + "\n", encoding="utf-8")
            self.git("add", ".")
            self.git("commit", "--quiet", "-m", name)
            self.commits.append(self.git("rev-parse", "HEAD"))
        # A partial repository with a local-only promisor. Even a broken guard
        # cannot contact a network service in this fixture.
        self.git("config", "remote.origin.url", str(self.repo / "absent-local-promisor"))
        self.git("config", "remote.origin.promisor", "true")
        self.git("config", "remote.origin.partialclonefilter", "blob:none")

    def git(self, *args: str) -> str:
        return str(run_git(args, cwd=self.repo, capture_output=True, text=True, check=True).stdout).strip()

    def remove_object(self, revision: str) -> tuple[str, bytes]:
        oid = self.git("rev-parse", revision)
        path = self.repo / ".git" / "objects" / oid[:2] / oid[2:]
        contents = path.read_bytes()
        path.unlink()
        return oid, contents

    def restore_object(self, oid: str, contents: bytes) -> None:
        (self.repo / ".git" / "objects" / oid[:2] / oid[2:]).write_bytes(contents)

    def parity_result(self, *, hosted: bool = False) -> unittest.TestResult:
        import test_provenance_attest_verify as parity

        case = parity.RealHistoryParityTests("test_real_history_modes_agree_on_recordless_changed_test_fatal")
        case.BASE, case.CANDIDATE = self.commits[0], self.commits[-1]
        result = unittest.TestResult()
        with mock.patch.object(parity, "ROOT", self.repo), \
                mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "true" if hosted else "false"}):
            case.run(result)
        return result

    def assert_missing_skip(self, result: unittest.TestResult, oid: str) -> None:
        self.assertEqual(result.errors, [])
        self.assertEqual(result.failures, [])
        self.assertEqual(len(result.skipped), 1)
        reason = result.skipped[0][1]
        self.assertIn("LOCAL_GIT_HISTORY_MISSING", reason)
        self.assertIn(oid, reason)
        self.assertIn("full clone", reason)
        self.assertIn("without --filter or --depth", reason)
        self.assertIn("before running tests", reason)

    def test_parity_missing_commit_tree_or_blob_is_named_skip(self) -> None:
        for commit in (self.commits[0], self.commits[-1]):
            for suffix in ("", "^{tree}", ":assets", ":assets/public_provenance_ledger.json", ":src/fixture.txt"):
                with self.subTest(commit=commit, object=suffix):
                    oid, contents = self.remove_object(commit + suffix)
                    try:
                        self.assert_missing_skip(self.parity_result(), oid)
                    finally:
                        self.restore_object(oid, contents)

    def test_parity_missing_promised_blob_still_fails_on_hosted_ci(self) -> None:
        oid, _contents = self.remove_object(self.commits[-1] + ":src/fixture.txt")
        result = self.parity_result(hosted=True)
        self.assertEqual(result.errors, [])
        self.assertEqual(result.skipped, [])
        self.assertEqual(len(result.failures), 1)
        self.assertIn("LOCAL_GIT_HISTORY_MISSING", result.failures[0][1])
        self.assertIn(oid, result.failures[0][1])

    def test_parity_missing_intermediate_commit_is_named_skip(self) -> None:
        oid, _contents = self.remove_object(self.commits[1])
        self.assert_missing_skip(self.parity_result(), oid)

    def test_shallow_ancestry_between_present_endpoints_is_unavailable(self) -> None:
        (self.repo / ".git" / "shallow").write_text(self.commits[-1] + "\n", encoding="ascii")
        self.remove_object(self.commits[1])
        self.assert_missing_skip(self.parity_result(), self.commits[-1])
        result = self.parity_result(hosted=True)
        self.assertEqual(result.errors, [])
        self.assertEqual(result.skipped, [])
        self.assertEqual(len(result.failures), 1)
        self.assertIn("shallow ancestry ends at", result.failures[0][1])

    def test_shallow_base_keeps_the_complete_required_ancestry(self) -> None:
        (self.repo / ".git" / "shallow").write_text(self.commits[0] + "\n", encoding="ascii")
        try:
            require_local_history(
                self.repo, (self.commits[0], self.commits[-1]), label="depth-three control",
                ranges=(f"{self.commits[0]}..{self.commits[-1]}",),
            )
        except unittest.SkipTest as error:
            self.fail(f"a boundary at the base leaves the needed ancestry intact: {error}")
        self.git("merge-base", "--is-ancestor", self.commits[0], self.commits[-1])

    def test_complete_unrelated_commits_are_not_missing_history(self) -> None:
        tree = self.git("rev-parse", self.commits[-1] + "^{tree}")
        unrelated = self.git("commit-tree", tree, "-m", "unrelated synthetic root")
        try:
            require_local_history(
                self.repo, (self.commits[0], unrelated), label="unrelated control",
                ranges=(f"{self.commits[0]}..{unrelated}",),
            )
        except unittest.SkipTest as error:
            self.fail(f"an unrelated history is a semantic result: {error}")
        result = run_git(["merge-base", "--is-ancestor", self.commits[0], unrelated], cwd=self.repo,
                         capture_output=True, check=False)
        self.assertEqual(result.returncode, 1)

    def test_present_objects_do_not_skip_or_hide_semantic_verifier_errors(self) -> None:
        try:
            require_local_history(self.repo, (self.commits[0], self.commits[-1]), label="positive control")
        except unittest.SkipTest as error:
            self.fail(f"complete local history must run: {error}")
        # The synthetic trees deliberately have no publication policy. Once all
        # objects are present, that verifier error must remain an error, not SKIP.
        result = self.parity_result()
        self.assertEqual(result.skipped, [])
        self.assertEqual(result.failures, [])
        self.assertEqual(len(result.errors), 1)
        self.assertIn("TRUSTED_POLICY_INVALID", result.errors[0][1])

    def test_git_process_errors_are_not_missing_history(self) -> None:
        absent_repo = self.repo / "not-a-repository"
        absent_repo.mkdir()
        with self.assertRaises(subprocess.CalledProcessError):
            require_local_history(absent_repo, ("HEAD",), label="invalid repository")
        with mock.patch(__name__ + ".run_git", side_effect=OSError("unreadable object store")):
            with self.assertRaisesRegex(OSError, "unreadable object store"):
                require_local_history(self.repo, ("HEAD",), label="I/O failure")

    def test_git_reports_of_unreadable_objects_are_errors_not_skips(self) -> None:
        actual = run_git

        def unreadable(args, **kwargs):
            result = actual(args, **kwargs)
            if args[0] == "rev-list":
                result.stdout += "?" + self.commits[0] + "\n"
                result.stderr = "error: object file is unreadable\n"
            return result

        with mock.patch(__name__ + ".run_git", side_effect=unreadable):
            with self.assertRaisesRegex(RuntimeError, "unreadable"):
                require_local_history(self.repo, (self.commits[-1],), label="unreadable object")

    def test_history_preflight_forces_offline_for_every_git_child(self) -> None:
        actual = run_git
        issued = []

        def checked(args, **kwargs):
            # Check before spawning: even a mutant never executes a child with
            # lazy fetch enabled, and the caller's external flag cannot mask it.
            self.assertEqual(os.environ.get("GIT_NO_LAZY_FETCH"), "1")
            self.assertEqual(os.environ.get("GIT_ALLOW_PROTOCOL"), "file")
            issued.append(args[0])
            return actual(args, **kwargs)

        with mock.patch.dict(os.environ, {"GIT_NO_LAZY_FETCH": "0"}), \
                mock.patch(__name__ + ".run_git", side_effect=checked):
            require_local_history(
                self.repo, (self.commits[0], self.commits[-1]), label="offline children",
                ranges=(f"{self.commits[0]}..{self.commits[-1]}",),
            )
            self.assertEqual(os.environ["GIT_NO_LAZY_FETCH"], "0")
        self.assertEqual(issued, ["cat-file", "rev-list", "rev-list", "rev-parse"])

    def test_offline_context_refuses_non_file_transport_before_running_a_helper(self) -> None:
        with offline_git():
            self.assertEqual(os.environ.get("GIT_NO_LAZY_FETCH"), "1")
            self.assertEqual(os.environ.get("GIT_ALLOW_PROTOCOL"), "file")
            # This invented transport has no helper and no network endpoint.
            # Git must reject its protocol, not try to execute a remote helper.
            refused = run_git(
                ["ls-remote", "offline-probe::synthetic"], cwd=self.repo,
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(refused.returncode, 0)
            self.assertIn("transport 'offline-probe' not allowed", refused.stderr)
            local = self.repo / "local-clone"
            run_git(["clone", "--quiet", "--no-checkout", str(self.repo), str(local)],
                    cwd=self.repo, capture_output=True, check=True)
            self.assertTrue((local / ".git" / "HEAD").is_file())

    def test_parity_keeps_both_production_verifier_calls_offline(self) -> None:
        import test_provenance_attest_verify as parity

        calls = []
        actual_run = subprocess.run

        def checked_process(*args, **kwargs):
            # An old or mutated parity reader must fail *before* any child can
            # inherit the deliberately hostile caller value below.
            environment = kwargs.get("env", os.environ)
            self.assertEqual(environment.get("GIT_NO_LAZY_FETCH"), "1")
            return actual_run(*args, **kwargs)

        def checked(**kwargs):
            self.assertEqual(os.environ.get("GIT_NO_LAZY_FETCH"), "1")
            calls.append(kwargs)
            return {"findings": [{"code": "TRUSTED_PATH_MISSING", "path": "tools/test_discovery_contract.py",
                                  "fatal": True}]}

        with mock.patch.dict(os.environ, {"GIT_NO_LAZY_FETCH": "0"}), \
                mock.patch.object(subprocess, "run", side_effect=checked_process), \
                mock.patch.object(parity.verifier, "verify", side_effect=checked), \
                mock.patch.object(parity.verifier, "verify_ephemeral", side_effect=checked):
            result = self.parity_result()
            self.assertEqual(os.environ["GIT_NO_LAZY_FETCH"], "0")
        self.assertEqual(result.errors, [])
        self.assertEqual(result.failures, [])
        self.assertEqual(result.skipped, [])
        self.assertEqual(len(calls), 2)

    def test_release_notes_need_the_notes_blob_not_unrelated_release_blobs(self) -> None:
        import test_compat_manifest as compat

        self.git("tag", "v0.0.0", self.commits[-1])
        self.remove_object(self.commits[-1] + ":src/fixture.txt")
        with mock.patch.object(compat, "ROOT", self.repo):
            try:
                self.assertEqual(compat._shipped_release_notes("v0.0.0", "RELEASE_NOTES_v0.0.0.md"),
                                 "Synthetic release notes: candidate\n")
            except unittest.SkipTest as error:
                self.fail(f"unrelated release blobs are not needed: {error}")
            oid, _contents = self.remove_object(self.commits[-1] + ":docs/RELEASE_NOTES_v0.0.0.md")
            with self.assertRaisesRegex(unittest.SkipTest, "LOCAL_GIT_HISTORY_MISSING.*" + oid):
                compat._shipped_release_notes("v0.0.0", "RELEASE_NOTES_v0.0.0.md")
            with mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "true"}):
                with self.assertRaisesRegex(AssertionError, "LOCAL_GIT_HISTORY_MISSING.*" + oid):
                    compat._shipped_release_notes("v0.0.0", "RELEASE_NOTES_v0.0.0.md")
            self.assertIsNone(compat._shipped_release_notes("v0.0.0", "absent.md"))

    def test_release_notes_need_only_their_own_tree_path(self) -> None:
        import test_compat_manifest as compat

        self.git("tag", "-a", "v0.0.0", "-m", "synthetic annotated tag", self.commits[-1])
        self.remove_object(self.commits[-1] + ":src")
        with mock.patch.object(compat, "ROOT", self.repo):
            try:
                self.assertEqual(compat._shipped_release_notes("v0.0.0", "RELEASE_NOTES_v0.0.0.md"),
                                 "Synthetic release notes: candidate\n")
            except unittest.SkipTest as error:
                self.fail(f"unrelated release trees are not needed: {error}")
            for suffix in (":docs", "^{tree}", ""):
                with self.subTest(missing=suffix or "annotated tag target"):
                    oid, contents = self.remove_object(self.commits[-1] + suffix)
                    try:
                        with self.assertRaisesRegex(unittest.SkipTest, "LOCAL_GIT_HISTORY_MISSING"):
                            compat._shipped_release_notes("v0.0.0", "RELEASE_NOTES_v0.0.0.md")
                    finally:
                        self.restore_object(oid, contents)

    def test_current_tree_readers_name_missing_local_objects(self) -> None:
        import test_fork_init
        import test_provenance_mode

        oid, _contents = self.remove_object(self.commits[-1] + ":src/fixture.txt")
        for module, case in ((test_fork_init, test_fork_init.AuthorityTest),
                             (test_provenance_mode, test_provenance_mode.ForkCheckRealAuditTest)):
            with self.subTest(reader=case.__name__), mock.patch.object(module, "ROOT", self.repo):
                try:
                    with self.assertRaisesRegex(unittest.SkipTest, "LOCAL_GIT_HISTORY_MISSING.*" + oid):
                        case.setUpClass()
                finally:
                    case.doClassCleanups()

    def test_private_replay_checks_public_objects_before_running_admission(self) -> None:
        import test_admit_paths as admission

        authority = self.repo / admission.admit_paths.TRUSTED_LEDGER
        authority.parent.mkdir(parents=True, exist_ok=True)
        authority.write_text('{"records": []}\n', encoding="utf-8")
        oid, _contents = self.remove_object(self.commits[-1] + ":src/fixture.txt")
        case = admission.RecompJsonRegressionTest("test_records_and_controls_are_byte_identical")
        case.BASE, case.PR_HEAD, case.ADMITTED = self.commits
        result = unittest.TestResult()
        with mock.patch.object(admission, "ROOT", self.repo), \
                mock.patch.dict(os.environ, {"NK_PRIVATE_AUTHORITY": str(self.repo)}):
            case.run(result)
        self.assert_missing_skip(result, oid)

    def test_private_replay_rejects_hidden_shallow_authority_history(self) -> None:
        import test_admit_paths as admission

        outside = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="nk-history-authority-")))
        authority = outside / "authority"
        run_git(["clone", "--quiet", "--no-checkout", str(self.repo), str(authority)],
                cwd=self.repo, capture_output=True, check=True)
        ledger = authority / admission.admit_paths.TRUSTED_LEDGER
        ledger.parent.mkdir(parents=True, exist_ok=True)
        ledger.write_text('{"records": []}\n', encoding="utf-8")
        (authority / ".git" / "shallow").write_text(self.commits[-1] + "\n", encoding="ascii")
        middle = self.commits[1]
        (authority / ".git" / "objects" / middle[:2] / middle[2:]).unlink()
        case = admission.RecompJsonRegressionTest("test_records_and_controls_are_byte_identical")
        case.BASE, case.PR_HEAD, case.ADMITTED = self.commits
        result = unittest.TestResult()
        with mock.patch.object(admission, "ROOT", self.repo), \
                mock.patch.dict(os.environ, {"NK_PRIVATE_AUTHORITY": str(authority)}):
            case.run(result)
        self.assert_missing_skip(result, self.commits[-1])
        self.assertIn("private admission replay", result.skipped[0][1])

    def test_full_walk_keeps_complete_history_and_ignores_unrelated_boundaries(self) -> None:
        tree = self.git("rev-parse", self.commits[-1] + "^{tree}")
        unrelated = self.git("commit-tree", tree, "-m", "unrelated shallow root")
        for boundary in (None, unrelated, self.commits[0]):
            with self.subTest(boundary=boundary):
                if boundary:
                    (self.repo / ".git" / "shallow").write_text(boundary + "\n", encoding="ascii")
                try:
                    require_local_history(self.repo, ("HEAD",), label="complete full walk", walk=True)
                except unittest.SkipTest as error:
                    self.fail(f"no required ancestor is hidden here: {error}")

    def test_current_tree_does_not_require_ancestors_behind_a_shallow_boundary(self) -> None:
        (self.repo / ".git" / "shallow").write_text(self.commits[-1] + "\n", encoding="ascii")
        self.remove_object(self.commits[1])
        try:
            require_local_history(self.repo, ("HEAD",), label="current tree only")
        except unittest.SkipTest as error:
            self.fail(f"this consumer requires no ancestry: {error}")


if __name__ == "__main__":
    unittest.main()
