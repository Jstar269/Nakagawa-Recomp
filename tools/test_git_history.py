# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Offline history fixtures and regressions for tests that read real Git objects.

Only tests import this module. Its repositories and history are source-authored
synthetic inputs; no public or private historical content is copied into them.
"""

from __future__ import annotations

from collections.abc import Iterator, Sequence
from contextlib import contextmanager
import functools
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from typing import cast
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


#: Git that knows GIT_NO_LAZY_FETCH only from the 2024 security backports (Ubuntu
#: 24.04's 2.43 is one) says this once per process when it declines a lazy fetch.
#: It is not a result: the answer for each object follows on stdout or as the fatal
#: line below.
LAZY_FETCH_DECLINED = "warning: lazy fetching disabled; some objects may not be available"
#: The same Git then dies on a named object that a promisor pack refers to and that is
#: absent, where newer Git answers "<id> missing". With lazy fetching disabled this
#: line means only that: the object is not in the local object store.
PROMISED_OBJECT_ABSENT = re.compile(r"fatal: could not fetch ([0-9a-f]{40}|[0-9a-f]{64}) from promisor remote")


def _inspect(repo: Path, args: Sequence[str], **kwargs):
    """Run one of the preflight's own Git reads, with untranslated diagnostics.

    The preflight tells an absent object from every other Git failure by what Git
    says, so its children use the C locale. The readers' own children are not touched.
    """
    return run_git(args, cwd=repo, env=os.environ | {"LC_ALL": "C"}, capture_output=True, **kwargs)


def _missing(
    objects: Sequence[str],
    *,
    label: str,
    revisions: Sequence[str],
    hosted_required: bool,
    detail: str = "required local objects",
) -> None:
    """Report absent history by name: a SKIP locally, a failure where hosted CI promises it."""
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


def require_all_local_history(repo: Path, *, label: str, hosted_required: bool = True) -> None:
    """Preflight every object the refs reach, for a reader of ``--all`` history.

    Such a reader reads what this checkout's refs reach, so a shallow boundary is
    not absence here: only an object Git would have to fetch is.
    """
    with offline_git():
        objects = _inspect(repo, ["rev-list", "--objects", "--no-object-names", "--missing=print", "--all", "--"],
                           text=True, check=True)
        if objects.stderr:
            raise RuntimeError(f"could not traverse local Git objects: {objects.stderr}")
        _missing([line[1:] for line in objects.stdout.splitlines() if line.startswith("?")],
                 label=label, revisions=("--all",), hosted_required=hosted_required)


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
    reasons for a local SKIP. Git says a named object is absent in one of two
    ways, by version: ``<name> missing``, or ``PROMISED_OBJECT_ABSENT``.
    Other Git errors propagate; semantic failures in the tested tool never enter
    this helper. Hosted jobs that promise the history fail when it is incomplete.
    ``ranges`` checks commit ancestry without requiring unrelated older trees.
    With ``recursive=False``, only the named objects themselves are required.
    """
    if not revisions:
        raise ValueError("a history check must name its required revisions")

    missing = functools.partial(_missing, label=label, revisions=revisions, hosted_required=hosted_required)

    with offline_git():
        checked = _inspect(
            repo, ["cat-file", "--batch-check=%(objectname) %(objecttype)"],
            input="".join(revision + "\n" for revision in revisions),
            text=True, check=False,
        )
        said = [line for line in checked.stderr.splitlines() if line != LAZY_FETCH_DECLINED]
        died = PROMISED_OBJECT_ABSENT.fullmatch(said[0]) if len(said) == 1 else None
        if checked.returncode == 128 and died:
            # Git stopped at the first absent object, so the later names are unanswered.
            missing([died.group(1)])
        checked.check_returncode()
        lines = checked.stdout.splitlines()
        if len(lines) != len(revisions) or said:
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
        objects = _inspect(repo, [*arguments, *object_ids, "--"], text=True, check=True)
        if objects.stderr:
            raise RuntimeError(f"could not traverse local Git objects: {objects.stderr}")
        missing([line[1:] for line in objects.stdout.splitlines() if line.startswith("?")])

        def incomplete_shallows(visited: Sequence[str]) -> list[str]:
            shallow = _inspect(repo, ["rev-parse", "--git-path", "shallow"], text=True, check=True)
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
                commit = _inspect(repo, ["cat-file", "commit", oid], check=True)
                if commit.stderr:
                    raise RuntimeError("could not inspect a shallow Git commit")
                header = commit.stdout.split(b"\n\n", 1)[0]
                if any(line.startswith(b"parent ") for line in header.splitlines()):
                    incomplete.append(oid)
            return incomplete

        if walk:
            missing(incomplete_shallows(objects.stdout.splitlines()), detail="shallow ancestry ends at")
        for history_range in ranges:
            ancestors = _inspect(repo, ["rev-list", "--missing=print", history_range, "--"], text=True, check=True)
            if ancestors.stderr:
                raise RuntimeError(f"could not traverse local Git ancestry: {ancestors.stderr}")
            missing([line[1:] for line in ancestors.stdout.splitlines() if line.startswith("?")])
            # A boundary at the base is sufficient; one between the endpoints
            # can hide required ancestry. Complete unrelated histories remain
            # semantic results for the verifier, not missing-history skips.
            relevant = incomplete_shallows(ancestors.stdout.splitlines())
            if relevant:
                base, candidate = history_range.split("..")
                ancestry = _inspect(repo, ["merge-base", "--is-ancestor", base, candidate], text=True, check=False)
                if ancestry.returncode == 1:
                    missing(relevant, detail="shallow ancestry ends at")
                ancestry.check_returncode()


class _SkipIsFailure:
    """A test result that records a skip as a failure and forwards everything else."""

    def __init__(self, result: unittest.TestResult) -> None:
        self._result = result

    def __getattr__(self, name: str):
        return getattr(self._result, name)

    def addSkip(self, test: unittest.TestCase, reason: str) -> None:
        try:
            raise AssertionError(f"a regression of this module never skips: {reason}")
        except AssertionError:
            self._result.addFailure(test, sys.exc_info())


class HistoryFixtureTests(unittest.TestCase):
    """Missing promised objects must be diagnosed before the historical verifier runs."""

    def run(self, result: unittest.TestResult | None = None) -> unittest.TestResult | None:
        # The readers under test answer with SkipTest. One that escapes a regression,
        # from a subtest too, would otherwise read as a result that nobody judged.
        return super().run(result if result is None else cast(unittest.TestResult, _SkipIsFailure(result)))

    def setUp(self) -> None:
        self.enterContext(mock.patch.dict(os.environ, {"GIT_NO_LAZY_FETCH": "1", "GITHUB_ACTIONS": "false"}))
        self.repo = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="nk-history-test-")))
        self.git("init", "--quiet", "--initial-branch=main")
        self.commits: list[str] = []
        for name in ("base", "middle", "candidate"):
            self.commits.append(self.commit(name, {
                "assets/public_provenance_ledger.json": json.dumps({"entries": [], "fixture": name}),
                "src/fixture.txt": name,
                "docs/RELEASE_NOTES_v0.0.0.md": "Synthetic release notes: " + name,
            }))
        # A partial repository with a local-only promisor. Even a broken guard
        # cannot contact a network service in this fixture.
        self.git("config", "remote.origin.url", str(self.repo / "absent-local-promisor"))
        self.git("config", "remote.origin.promisor", "true")
        self.git("config", "remote.origin.partialclonefilter", "blob:none")

    def git(self, *args: str) -> str:
        return str(run_git(args, cwd=self.repo, capture_output=True, text=True, check=True).stdout).strip()

    def commit(self, message: str, files: dict[str, str]) -> str:
        for path, content in files.items():
            target = self.repo / path
            target.parent.mkdir(parents=True, exist_ok=True)
            # Bytes, not text: on Windows write_text ends the line with CRLF, and the
            # blob would then differ from the one every other platform commits.
            target.write_bytes((content + "\n").encode("utf-8"))
        self.git("add", ".")
        self.git("commit", "--quiet", "-m", message)
        return self.git("rev-parse", "HEAD")

    @staticmethod
    def remove_loose_object(repo: Path, oid: str) -> bytes:
        path = repo / ".git" / "objects" / oid[:2] / oid[2:]
        contents = path.read_bytes()
        # Git writes loose objects read-only, and Windows refuses to delete a
        # read-only file.
        path.chmod(0o644)
        path.unlink()
        return contents

    def remove_object(self, revision: str) -> tuple[str, bytes]:
        oid = self.git("rev-parse", revision)
        return oid, self.remove_loose_object(self.repo, oid)

    def restore_object(self, oid: str, contents: bytes) -> None:
        (self.repo / ".git" / "objects" / oid[:2] / oid[2:]).write_bytes(contents)

    def partial_clone(self) -> Path:
        """A real blob-filtered clone of the fixture, checked out as a contributor has it.

        The checkout brought the current tree's blobs; every older blob is promised
        by the remote and absent. The remote is the fixture itself behind a
        ``file://`` URL, so a reader whose guard fails fetches from this machine's
        temporary directory, never from a network service, and the fetch shows as a
        new file in the clone's object store.
        """
        self.git("config", "uploadpack.allowFilter", "true")
        self.git("config", "uploadpack.allowAnySHA1InWant", "true")
        clone = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="nk-history-partial-"))) / "clone"
        # The clone's own checkout is the one lazy fetch this module allows.
        run_git(["clone", "--quiet", "--filter=blob:none", self.repo.as_uri(), str(clone)], cwd=self.repo,
                env=os.environ | {"GIT_NO_LAZY_FETCH": "0"}, capture_output=True, check=True)
        self.assertEqual((clone / "src" / "fixture.txt").read_bytes(), b"candidate\n")
        return clone

    @staticmethod
    def object_files(repo: Path) -> list[str]:
        """Every file of the object store: a lazy fetch adds a promisor pack to it."""
        objects = repo / ".git" / "objects"
        return sorted(path.relative_to(objects).as_posix() for path in objects.rglob("*") if path.is_file())

    @contextmanager
    def lazy_fetch_requested(self) -> Iterator[list[list[str]]]:
        """Run a reader whose caller exported ``GIT_NO_LAZY_FETCH=0``; yield its Git children.

        Each ``subprocess.run`` of Git is checked before it starts, so a reader that
        lost its fence fails here and no child ever runs with lazy fetching enabled.
        """
        actual = subprocess.run
        started: list[list[str]] = []

        def checked(*args, **kwargs):
            command = list(args[0] if args else kwargs["args"])
            if command[0] == "git":
                environment = kwargs.get("env") or os.environ
                self.assertEqual(environment.get("GIT_NO_LAZY_FETCH"), "1", command)
                started.append(command)
            return actual(*args, **kwargs)

        with mock.patch.dict(os.environ, {"GIT_NO_LAZY_FETCH": "0"}), \
                mock.patch.object(subprocess, "run", side_effect=checked):
            yield started

    def parity_result(self, *, hosted: bool = False, repo: Path | None = None) -> unittest.TestResult:
        import test_provenance_attest_verify as parity

        case = parity.RealHistoryParityTests("test_real_history_modes_agree_on_recordless_changed_test_fatal")
        case.BASE, case.CANDIDATE = self.commits[0], self.commits[-1]
        result = unittest.TestResult()
        with mock.patch.object(parity, "ROOT", repo or self.repo), \
                mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "true" if hosted else "false"}):
            case.run(result)
        return result

    #: The history audit's two tests that read this checkout's history: production call and label.
    AUDIT_READERS = {
        "test_full_history_audit_report_generation": ("generate_full_history_audit_report", "full-history audit report"),
        "test_repository_baseline": ("get_repository_baseline", "repository baseline"),
    }

    def audit_result(self, repo: Path, name: str, *, hosted: bool = False) -> tuple[unittest.TestResult, mock.Mock]:
        """Run one of the history audit's real-history tests over ``repo``; also return its production call."""
        import history_audit
        import test_history_audit

        production = self.AUDIT_READERS[name][0]
        # nightly_tier decides when the module is imported; this regression runs the
        # test's body in every tier.
        body = getattr(test_history_audit.TestHistoryAudit, name)
        body = getattr(body, "__wrapped__", body)

        def audited(*args, **kwargs):
            # A failure here is the test's failure: the report may not start unfenced.
            self.assertEqual(os.environ.get("GIT_NO_LAZY_FETCH"), "1")
            return mock.DEFAULT

        result = unittest.TestResult()
        with mock.patch.object(test_history_audit.TestHistoryAudit, name, body), \
                mock.patch.object(history_audit, "ROOT", repo), \
                mock.patch.object(history_audit, production, side_effect=audited,
                                  wraps=getattr(history_audit, production)) as report, \
                mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "true" if hosted else "false",
                                             "GIT_NO_LAZY_FETCH": "0"}):
            test_history_audit.TestHistoryAudit(name).run(result)
        return result, report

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

    def test_a_skip_that_escapes_a_regression_of_this_module_is_a_failure(self) -> None:
        class Escaped(HistoryFixtureTests):
            def setUp(self) -> None:
                pass

            def runTest(self) -> None:
                with self.subTest("a reader's answer nobody judged"):
                    raise unittest.SkipTest("LOCAL_GIT_HISTORY_MISSING: escaped")

        result = unittest.TestResult()
        Escaped().run(result)
        self.assertEqual((result.skipped, result.errors), ([], []))
        self.assertEqual(len(result.failures), 1)
        self.assertIn("never skips: LOCAL_GIT_HISTORY_MISSING: escaped", result.failures[0][1])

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
            require_all_local_history(self.repo, label="offline children")
            self.assertEqual(os.environ["GIT_NO_LAZY_FETCH"], "0")
        self.assertEqual(issued, ["cat-file", "rev-list", "rev-list", "rev-parse", "rev-list"])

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
        self.remove_loose_object(authority, self.commits[1])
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

    def test_current_tree_does_not_require_older_blobs(self) -> None:
        # A blob-filtered clone lacks the blobs of older commits. A reader of the
        # current tree must still run there, not skip with the history readers.
        self.remove_object(self.commits[0] + ":src/fixture.txt")
        try:
            require_local_history(self.repo, ("HEAD",), label="current tree only")
        except unittest.SkipTest as error:
            self.fail(f"the current tree is complete: {error}")
        with self.assertRaisesRegex(unittest.SkipTest, "LOCAL_GIT_HISTORY_MISSING"):
            require_local_history(self.repo, ("HEAD",), label="whole history", walk=True)

    def test_all_refs_preflight_covers_every_ref_and_stops_at_a_shallow_boundary(self) -> None:
        self.git("checkout", "--quiet", "-b", "side", self.commits[0])
        self.commit("side", {"src/side.txt": "side"})
        self.git("checkout", "--quiet", "main")
        oid, contents = self.remove_object("side:src/side.txt")
        try:
            require_local_history(self.repo, ("HEAD",), label="one ref", walk=True)
        except unittest.SkipTest as error:
            self.fail(f"HEAD does not reach the other branch: {error}")
        with self.assertRaisesRegex(unittest.SkipTest, "LOCAL_GIT_HISTORY_MISSING: every ref.*" + oid):
            require_all_local_history(self.repo, label="every ref")
        with mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "true"}):
            with self.assertRaisesRegex(AssertionError, "LOCAL_GIT_HISTORY_MISSING: every ref.*" + oid):
                require_all_local_history(self.repo, label="every ref")
            with self.assertRaisesRegex(unittest.SkipTest, "LOCAL_GIT_HISTORY_MISSING: every ref.*" + oid):
                require_all_local_history(self.repo, label="every ref", hosted_required=False)
        self.restore_object(oid, contents)
        # A reader of every ref reads what the refs reach: nothing behind a boundary.
        self.git("branch", "--quiet", "-D", "side")
        (self.repo / ".git" / "shallow").write_text(self.commits[-1] + "\n", encoding="ascii")
        self.remove_object(self.commits[1])
        try:
            require_all_local_history(self.repo, label="shallow checkout")
        except unittest.SkipTest as error:
            self.fail(f"no ref reaches behind the shallow boundary: {error}")

    def test_git_that_dies_on_an_absent_promised_object_gives_the_named_skip(self) -> None:
        # What Ubuntu 24.04's Git 2.43 answers, replayed so that every Git checks it:
        # the batch stops at the absent object with a fatal line, after one warning.
        absent = "ab" * 20
        actual = run_git

        def old_git(args, **kwargs):
            if args[0] != "cat-file":
                self.fail(f"nothing may be read after the absent object: {args}")
            return subprocess.CompletedProcess(
                args, 128, stdout=self.commits[0] + " commit\n",
                stderr=f"{LAZY_FETCH_DECLINED}\nfatal: could not fetch {absent} from promisor remote\n",
            )

        with mock.patch(__name__ + ".run_git", side_effect=old_git):
            with self.assertRaisesRegex(unittest.SkipTest, "LOCAL_GIT_HISTORY_MISSING.*" + absent):
                require_local_history(self.repo, (self.commits[0], absent), label="older Git")
            with mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "true"}):
                with self.assertRaisesRegex(AssertionError, "LOCAL_GIT_HISTORY_MISSING.*" + absent):
                    require_local_history(self.repo, (self.commits[0], absent), label="older Git")

        def warned(args, **kwargs):
            # The same Git, for an absent object no promisor pack refers to.
            result = actual(args, **kwargs)
            if args[0] == "cat-file":
                result.stdout = absent + " missing\n"
                result.stderr = LAZY_FETCH_DECLINED + "\n"
            return result

        with mock.patch(__name__ + ".run_git", side_effect=warned):
            with self.assertRaisesRegex(unittest.SkipTest, "LOCAL_GIT_HISTORY_MISSING.*" + absent):
                require_local_history(self.repo, (absent,), label="older Git")

    def test_only_the_absent_object_diagnostic_is_a_skip(self) -> None:
        absent = "ab" * 20
        fatal = f"fatal: could not fetch {absent} from promisor remote\n"
        for returncode, stderr, error in (
            (128, "fatal: unable to read " + absent + "\n", subprocess.CalledProcessError),
            (128, fatal + "error: object file is unreadable\n", subprocess.CalledProcessError),
            (128, "fatal: could not fetch main from promisor remote\n", subprocess.CalledProcessError),
            (1, fatal, subprocess.CalledProcessError),
            (0, fatal, RuntimeError),
            (0, "warning: something else happened\n", RuntimeError),
        ):
            with self.subTest(returncode=returncode, stderr=stderr):
                # The answer on stdout is complete, so only the diagnostic decides.
                answer = subprocess.CompletedProcess(["git"], returncode, stdout=self.commits[0] + " commit\n",
                                                     stderr=stderr)
                with mock.patch(__name__ + ".run_git", return_value=answer):
                    with self.assertRaises(error):
                        require_local_history(self.repo, (self.commits[0],), label="other Git failure",
                                              recursive=False)

    def test_preflight_reads_git_diagnostics_untranslated(self) -> None:
        actual = run_git
        locales = []

        def checked(args, **kwargs):
            locales.append(kwargs["env"].get("LC_ALL"))
            return actual(args, **kwargs)

        with mock.patch.dict(os.environ, {"LC_ALL": "de_DE.UTF-8"}), \
                mock.patch(__name__ + ".run_git", side_effect=checked):
            require_local_history(self.repo, (self.commits[0], self.commits[-1]), label="locale",
                                  ranges=(f"{self.commits[0]}..{self.commits[-1]}",))
            require_all_local_history(self.repo, label="locale")
            self.assertEqual(os.environ["LC_ALL"], "de_DE.UTF-8")
        self.assertEqual(locales, ["C"] * 5)

    def test_partial_clone_names_absent_blobs_and_fetches_nothing(self) -> None:
        old_blob = self.git("rev-parse", self.commits[0] + ":src/fixture.txt")
        clone = self.partial_clone()
        before = self.object_files(clone)
        with mock.patch.dict(os.environ, {"GIT_NO_LAZY_FETCH": "0"}):
            for revisions, options, named in (
                # A named object: Git 2.43 dies here, newer Git answers "missing".
                ((old_blob,), {"recursive": False}, old_blob),
                # A path to it: Git names the path or the object, by version.
                ((self.commits[0] + ":src/fixture.txt",), {"recursive": False}, ""),
                # Reached from a present commit.
                ((self.commits[0],), {}, old_blob),
                (("HEAD",), {"walk": True}, ""),
                ((self.commits[0], "HEAD"), {"ranges": (f"{self.commits[0]}..HEAD",)}, old_blob),
            ):
                with self.subTest(revisions=revisions, options=options):
                    with self.assertRaisesRegex(unittest.SkipTest, "LOCAL_GIT_HISTORY_MISSING.*" + named):
                        require_local_history(clone, revisions, label="partial clone", **options)
            with self.assertRaisesRegex(unittest.SkipTest, "LOCAL_GIT_HISTORY_MISSING"):
                require_all_local_history(clone, label="partial clone")
            with mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "true"}):
                with self.assertRaisesRegex(AssertionError, "LOCAL_GIT_HISTORY_MISSING.*" + old_blob):
                    require_local_history(clone, (old_blob,), label="partial clone", recursive=False)
            # The checkout fetched the current tree, so its readers run.
            try:
                require_local_history(clone, ("HEAD",), label="current tree")
            except unittest.SkipTest as error:
                self.fail(f"the current tree is complete in a blob-filtered clone: {error}")
        self.assertEqual(self.object_files(clone), before)

    def test_history_readers_skip_by_name_in_a_partial_clone_and_fetch_nothing(self) -> None:
        import test_compat_manifest as compat

        self.git("tag", "v0.0.0", self.commits[0])
        self.git("tag", "v0.0.1", self.commits[-1])
        old_notes = self.git("rev-parse", self.commits[0] + ":docs/RELEASE_NOTES_v0.0.0.md")
        clone = self.partial_clone()
        before = self.object_files(clone)
        with mock.patch.dict(os.environ, {"GIT_NO_LAZY_FETCH": "0"}):
            parity = self.parity_result(repo=clone)
            self.assertEqual((parity.errors, parity.failures), ([], []))
            self.assertEqual(len(parity.skipped), 1)
            self.assertIn("LOCAL_GIT_HISTORY_MISSING: real-history provenance parity", parity.skipped[0][1])
            with mock.patch.object(compat, "ROOT", clone):
                with self.assertRaisesRegex(unittest.SkipTest, "LOCAL_GIT_HISTORY_MISSING.*" + old_notes):
                    compat._shipped_release_notes("v0.0.0", "RELEASE_NOTES_v0.0.0.md")
                # The release whose notes blob the checkout holds is still compared.
                self.assertEqual(compat._shipped_release_notes("v0.0.1", "RELEASE_NOTES_v0.0.0.md"),
                                 "Synthetic release notes: candidate\n")
        for name, (_production, label) in self.AUDIT_READERS.items():
            with self.subTest(reader=name):
                audit, report = self.audit_result(clone, name)
                self.assertEqual((audit.errors, audit.failures), ([], []))
                self.assertEqual(len(audit.skipped), 1)
                self.assertIn(f"LOCAL_GIT_HISTORY_MISSING: {label}", audit.skipped[0][1])
                report.assert_not_called()
        self.assertEqual(self.object_files(clone), before)

    def test_current_tree_readers_run_offline_in_a_partial_clone(self) -> None:
        import test_fork_init
        import test_provenance_mode

        # The fork check reads the candidate's profile from its committed tree.
        admitted = test_provenance_mode.ForkCheckRealAuditTest.ADMITTED
        self.commit("profile", {test_provenance_mode.pm.POLICY: json.dumps({"include_paths": [admitted]})})
        clone = self.partial_clone()
        head = self.git("rev-parse", "HEAD^{tree}")
        before = self.object_files(clone)
        seeded = []

        def seed(repo, authority, *args, **kwargs):
            self.assertEqual(os.environ.get("GIT_NO_LAZY_FETCH"), "1")
            seeded.append(repo)
            return {"records": 0}

        authority = test_fork_init.AuthorityTest
        with mock.patch.object(test_fork_init, "ROOT", clone), \
                mock.patch.object(test_fork_init.fork_init, "init", side_effect=seed), \
                self.lazy_fetch_requested():
            try:
                authority.setUpClass()
            except unittest.SkipTest as error:
                self.fail(f"the fork authority reads only the current tree: {error}")
            finally:
                if "scratch" in vars(authority):
                    authority.scratch.cleanup()
                authority.doClassCleanups()
        self.assertEqual(seeded, [clone])

        fork_check = test_provenance_mode.ForkCheckRealAuditTest
        with mock.patch.object(test_provenance_mode, "ROOT", clone), self.lazy_fetch_requested() as started:
            try:
                fork_check.setUpClass()
                self.assertEqual(fork_check.head_tree, head)
            except unittest.SkipTest as error:
                self.fail(f"the fork check reads only the current tree: {error}")
            finally:
                fork_check.doClassCleanups()
        self.assertIn("write-tree", [argument for command in started for argument in command])
        self.assertEqual(self.object_files(clone), before)

    def test_release_notes_reader_keeps_its_own_git_children_offline(self) -> None:
        import test_compat_manifest as compat

        self.git("tag", "v0.0.0", self.commits[-1])
        notes = self.repo / "docs" / "RELEASE_NOTES_v0.0.0.md"
        with mock.patch.object(compat, "ROOT", self.repo), self.lazy_fetch_requested() as started:
            self.assertEqual(compat._released_notes(), [(notes, "v0.0.0")])
            self.assertEqual([command[3] for command in started], ["tag"])
            self.assertEqual(compat._shipped_release_notes("v0.0.0", notes.name),
                             "Synthetic release notes: candidate\n")
        own = [command[3] for command in started if command[1] == "-C"]
        self.assertEqual(own, ["tag", "rev-parse", "ls-tree", "ls-tree", "show"])

    def test_private_replay_keeps_its_admission_offline(self) -> None:
        import test_admit_paths as admission

        class Reached(Exception):
            """The replay passed its preflight and started its own Git reads."""

        def reached(*args, **kwargs):
            self.assertEqual(os.environ.get("GIT_NO_LAZY_FETCH"), "1")
            raise Reached

        ledger = self.repo / admission.admit_paths.TRUSTED_LEDGER
        ledger.parent.mkdir(parents=True, exist_ok=True)
        ledger.write_text('{"records": []}\n', encoding="utf-8")
        case = admission.RecompJsonRegressionTest("test_records_and_controls_are_byte_identical")
        case.BASE, case.PR_HEAD, case.ADMITTED = self.commits
        result = unittest.TestResult()
        with mock.patch.object(admission, "ROOT", self.repo), \
                mock.patch.object(admission, "git", side_effect=reached), \
                mock.patch.dict(os.environ, {"NK_PRIVATE_AUTHORITY": str(self.repo), "GIT_NO_LAZY_FETCH": "0"}):
            case.run(result)
        self.assertEqual((result.failures, result.skipped), ([], []))
        self.assertEqual(len(result.errors), 1)
        self.assertIn("Reached", result.errors[0][1])

    def test_history_audit_readers_run_offline_on_complete_history(self) -> None:
        for boundary in (None, self.commits[-1]):
            if boundary:
                # The audit reads what the refs reach: a shallow checkout is complete for it.
                (self.repo / ".git" / "shallow").write_text(boundary + "\n", encoding="ascii")
            for name in self.AUDIT_READERS:
                with self.subTest(reader=name, shallow=boundary):
                    result, report = self.audit_result(self.repo, name)
                    self.assertEqual((result.errors, result.failures, result.skipped), ([], [], []))
                    self.assertEqual(report.call_args_list[0].args, (self.repo,))

    def test_history_audit_readers_name_absent_objects_before_reading(self) -> None:
        oid, _contents = self.remove_object(self.commits[0] + ":src/fixture.txt")
        for name, (_production, label) in self.AUDIT_READERS.items():
            with self.subTest(reader=name):
                result, report = self.audit_result(self.repo, name)
                self.assert_missing_skip(result, oid)
                self.assertIn(label, result.skipped[0][1])
                report.assert_not_called()
                result, report = self.audit_result(self.repo, name, hosted=True)
                self.assertEqual((result.errors, result.skipped), ([], []))
                self.assertEqual(len(result.failures), 1)
                self.assertIn("LOCAL_GIT_HISTORY_MISSING", result.failures[0][1])
                report.assert_not_called()

if __name__ == "__main__":
    unittest.main()
