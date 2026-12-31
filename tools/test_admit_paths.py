#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for ``tools/admit_paths.py``, single and batched public-path admissions.

The synthetic cases build a real public repository and a real stand-in for the
private authority repository, then run the whole admission, including the
real ``admit-new-reviewed``.  ``RecompJsonRegressionTest`` replays the
2026-10-22 ``.recomp.json`` admission and requires the same admission record
and the same tree, apart from the canonical profile and the claims ledger; it
needs the private authority checkout (``NK_PRIVATE_AUTHORITY``) and the public
commits of that admission, and is skipped (NOT_RUN) without them.
"""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from typing import TYPE_CHECKING, Any, cast

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import admit_paths  # noqa: E402
from admit_paths import AdmitError  # noqa: E402
import provenance_attest_verify as verifier  # noqa: E402
import provenance_ledger  # noqa: E402
import test_provenance_ledger  # noqa: E402
from test_git_history import offline_git, require_local_history  # noqa: E402

if TYPE_CHECKING:
    from tools.admit_paths import AdmissionResult
else:
    AdmissionResult = admit_paths.AdmissionResult

#: Commits run by the tool need an identity, and a host's own Git configuration
#: must not change what the tests observe.
#:
#: Every git command a fixture or the tool runs must also be finished when it
#: returns. `git commit`, `merge` and `fetch` otherwise start
#: `git maintenance run --auto --detach`, and Git 2.55's default geometric
#: strategy repacks in that detached process whenever two or more loose objects
#: share the objects/17 directory, which depends on the commit hashes. The repack
#: then writes .git/objects while TemporaryDirectory removes the tree, and the
#: cleanup fails with ENOTEMPTY. The same settings as
#: nk_core/git_isolation.isolated_git_env, in the environment so that the
#: repositories the tests create keep their default configuration.
#:
#: ``GIT_EDITOR`` and ``GIT_SEQUENCE_EDITOR`` are also pinned to ``true``: Git
#: checks ``$GIT_EDITOR`` before ``-c core.editor=true``, so a caller exporting
#: ``GIT_EDITOR=false`` (or an interactive editor) would otherwise break
#: ``git rebase --continue`` inside the fixture.
GIT_ENV = {
    "GIT_AUTHOR_NAME": "Nakagawa Recomp Tests",
    "GIT_AUTHOR_EMAIL": "tests@nakagawa-recomp.invalid",
    "GIT_COMMITTER_NAME": "Nakagawa Recomp Tests",
    "GIT_COMMITTER_EMAIL": "tests@nakagawa-recomp.invalid",
    "GIT_CONFIG_GLOBAL": os.devnull,
    "GIT_CONFIG_NOSYSTEM": "1",
    "GIT_CONFIG_COUNT": "3",
    "GIT_CONFIG_KEY_0": "gc.auto",
    "GIT_CONFIG_VALUE_0": "0",
    "GIT_CONFIG_KEY_1": "maintenance.auto",
    "GIT_CONFIG_VALUE_1": "false",
    "GIT_CONFIG_KEY_2": "gc.autoDetach",
    "GIT_CONFIG_VALUE_2": "false",
    "GIT_EDITOR": "true",
    "GIT_SEQUENCE_EDITOR": "true",
}


def git(cwd: Path, *args: str) -> str:
    env = {**os.environ, **GIT_ENV}
    return subprocess.run(
        ["git", *args], cwd=cwd, env=env, check=True, capture_output=True, text=True,
    ).stdout.strip()


def git_bytes(cwd: Path, *args: str) -> bytes:
    env = {**os.environ, **GIT_ENV}
    return subprocess.run(
        ["git", *args], cwd=cwd, env=env, check=True, capture_output=True,
    ).stdout


def write(root: Path, relative: str, content: str) -> None:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8", newline="\n")


_REAL_HOOK_CHECK = admit_paths.check_rewriting_hooks


def setUpModule() -> None:
    # Every admission first applies the byte-rewriting hooks' rules; HookCheckTest covers that
    # step, so the synthetic content elsewhere need not be shaped for it.
    patcher = mock.patch.object(admit_paths, "check_rewriting_hooks", return_value=[])
    patcher.start()
    unittest.addModuleCleanup(patcher.stop)


def authority_claims(fixture: "_Fixture"):
    """``claim_of`` over the fixture authority's committed ledger, as the attestation derives it."""
    records = provenance_ledger._detailed_records(json.loads(
        (fixture.authority / admit_paths.TRUSTED_LEDGER).read_text(encoding="utf-8")))
    return lambda path: provenance_ledger.admission_claim(path, records.get(path))


def assert_policy_delta(
    testcase: unittest.TestCase, fixture: "_Fixture", record: str, *,
    baseline: bytes, candidate: bytes, files: dict[str, bytes],
) -> dict[str, list[str]]:
    """The stored V4 delta is named after its selector and approves exactly ``baseline`` -> ``candidate``.

    ``files`` are the candidate's new files; the delta binds each one's origin claim.
    """
    testcase.assertTrue(record.startswith(f"{admit_paths.POLICY_DELTAS_V4}/"), record)
    raw = (fixture.authority / record).read_bytes()
    testcase.assertEqual(Path(record).stem, provenance_ledger.policy_delta_v4_key(
        json.loads(baseline.decode("utf-8")), json.loads(candidate.decode("utf-8"))))
    with tempfile.TemporaryDirectory() as scratch:
        policy_file = Path(scratch) / "candidate-policy.json"
        policy_file.write_bytes(candidate)
        candidate_policy = admit_paths.load_policy(policy_file)
    return cast(
        dict[str, list[str]],
        provenance_ledger.verify_policy_delta_v4(
            raw, baseline_policy_bytes=baseline, candidate_policy_bytes=candidate,
            base_blobs={}, candidate_blobs=files, candidate_policy=candidate_policy,
            claim_of=authority_claims(fixture),
        ),
    )  # The verifier returns normalized string path lists and rule-change names.


#: The directory a ``_Fixture`` built (the public repository, the authority repository and its bare
#: remote) for each list of extra authority records, copied before any test changed it, and its base
#: commit. A later fixture with the same records starts from a copy: building one runs twelve git
#: processes, a push among them, and a copy runs three. Each test changes only its own copy. The
#: module cleanup that removes a template's directory also forgets it.
_FIXTURE_TEMPLATES: dict[str, tuple[Path, str]] = {}


def _run_as_two_suites(test_names: list[str]) -> subprocess.CompletedProcess[str]:
    """Run ``test_names`` as two successive unittest suites in one new interpreter.

    Each suite run ends with this module's cleanups, as a second suite in the same process
    sees them. The exit status is the number of the first run that did not pass, or 0.
    """
    script = (
        "import sys, unittest\n"
        "for run in (1, 2):\n"
        "    suite = unittest.defaultTestLoader.loadTestsFromNames(sys.argv[1:])\n"
        "    result = unittest.TextTestRunner(stream=sys.stderr).run(suite)\n"
        "    if not result.wasSuccessful() or result.skipped or result.testsRun != len(sys.argv) - 1:\n"
        "        sys.exit(run)\n"
    )
    return subprocess.run(
        [sys.executable, "-c", script, *test_names],
        cwd=ROOT, capture_output=True, text=True, check=False,
    )


class FixtureTemplateRerunTest(unittest.TestCase):
    def test_a_second_suite_in_the_same_process_builds_a_new_fixture(self) -> None:
        """A cached fixture never outlives the module cleanup that removes its directory."""
        run = _run_as_two_suites([
            "tools.test_admit_paths.AdmitPathsTest.test_admission_commit_merges_into_the_pull_request",
        ])
        self.assertEqual(run.returncode, 0, run.stderr[-4000:])


class _Fixture:
    """A synthetic public repository, its pull request branch, and an authority repository."""

    POLICY = {
        "name": "public-safe-v1",
        "profile_version": "2.0.0",
        "min_tool_version": "0.4.0",
        "build_mode": "PUBLIC_SAFE=1",
        "default_disposition": "REJECT",
        "exclude_prefixes": [],
        "exclude_globs": [],
        "exclude_paths": ["docs/private-notes.md"],
        "include_paths": sorted([
            "README.md", "docs/guide.md", "src/rt/existing.c", "assets/release_manifest.json",
            "assets/public_source_profile.json", "assets/public_provenance_ledger.json",
            "PUBLIC_EXPORT.json",
        ]),
    }

    def __init__(self, testcase: unittest.TestCase, records: list[dict] | None = None) -> None:
        self.tmp = Path(testcase.enterContext(tempfile.TemporaryDirectory()))
        testcase.enterContext(mock.patch.dict(os.environ, GIT_ENV))

        self.pr = self.tmp / "public"
        self.remote = self.tmp / "authority.git"
        self.authority = self.tmp / "authority"
        key = json.dumps(records or [], sort_keys=True)
        recorded = _FIXTURE_TEMPLATES.get(key)
        if recorded is not None:
            template, self.base = recorded
            shutil.copytree(template, self.tmp, dirs_exist_ok=True)
            # The authority's remote is named by its absolute path, which is this fixture's own.
            git(self.authority, "remote", "set-url", "origin", str(self.remote))
            # The copies have new file times, so each index is refreshed as a fresh build's would be.
            for checkout in (self.pr, self.authority):
                git(checkout, "update-index", "-q", "--refresh")
            return
        self._build(records)
        store = tempfile.TemporaryDirectory(prefix="nk-admit-fixture-")

        def forget_and_remove() -> None:
            # Forget the template with its directory, so a later run in the same process
            # builds a new fixture instead of copying a removed path.
            _FIXTURE_TEMPLATES.pop(key, None)
            store.cleanup()

        unittest.addModuleCleanup(forget_and_remove)
        template = Path(store.name) / "fixture"
        shutil.copytree(self.tmp, template)
        _FIXTURE_TEMPLATES[key] = (template, self.base)

    def _build(self, records: list[dict] | None) -> None:
        self.pr.mkdir()
        git(self.pr, "init", "-q", "-b", "main")
        write(self.pr, "README.md", "# Synthetic admission fixture\n")
        write(self.pr, "docs/guide.md", "# Guide\n\nSynthetic fixture.\n")
        write(self.pr, "src/rt/existing.c", "// SPDX-License-Identifier: GPL-3.0-or-later\nint existing(void);\n")
        write(self.pr, "assets/release_manifest.json", '{"name": "synthetic", "components": []}\n')
        write(self.pr, "assets/public_source_profile.json", json.dumps(self.POLICY, indent=2) + "\n")
        write(self.pr, "assets/public_provenance_ledger.json", "{}\n")
        write(self.pr, "PUBLIC_EXPORT.json", "{}\n")
        git(self.pr, "add", "-A")
        git(self.pr, "commit", "-qm", "synthetic base")
        self.base = git(self.pr, "rev-parse", "HEAD")
        git(self.pr, "update-ref", "refs/remotes/origin/main", self.base)
        git(self.pr, "checkout", "-q", "-b", "docs/new-pages-20261022")

        git(self.tmp, "init", "-q", "--bare", "-b", "main", str(self.remote))
        self.authority.mkdir()
        git(self.authority, "init", "-q", "-b", "main")
        ledger = {"records": [
            {"id": "PROV-EXISTING", "classification": "project-authored-independent",
             "evidence_tier": "H", "paths": ["src/rt/existing.c"]},
            *(records or []),
        ]}
        write(self.authority, admit_paths.TRUSTED_LEDGER, json.dumps(ledger, indent=2) + "\n")
        write(self.authority, "src/unrelated.c", "int unrelated;\n")
        git(self.authority, "add", "-A")
        git(self.authority, "commit", "-qm", "synthetic authority")
        git(self.authority, "remote", "add", "origin", str(self.remote))
        git(self.authority, "push", "-q", "origin", "main")

    def add(self, relative: str, content: str) -> str:
        write(self.pr, relative, content)
        git(self.pr, "add", relative)
        git(self.pr, "commit", "-qm", f"add {relative}")
        return hashlib.sha256(content.encode("utf-8")).hexdigest()

    def new_pr(self, slug: str, relative: str, content: str) -> tuple[Path, str]:
        """Create an independent PR worktree with its path and canonical profile committed."""
        branch = f"docs/{slug}-2026-10-22"
        if not hasattr(self, "_first_pr_created"):
            root = self.pr
            git(root, "checkout", "-q", "-b", branch, self.base)
            self._first_pr_created = True
        else:
            root = self.tmp / f"pr-{slug}"
            git(self.pr, "worktree", "add", "-q", "-b", branch, str(root), self.base)
        write(root, relative, content)
        git(root, "add", relative)
        git(root, "commit", "-qm", f"add {relative}")
        base_policy = (git(root, "show", f"{self.base}:assets/public_source_profile.json") + "\n").encode("utf-8")
        profile, _ = admit_paths._candidate_policy(base_policy, {relative})
        (root / "assets/public_source_profile.json").write_bytes(profile)
        git(root, "add", "assets/public_source_profile.json")
        git(root, "commit", "-qm", f"include {relative}")
        return root, branch

    def admit(self, *paths: str, **kwargs) -> AdmissionResult:
        kwargs.setdefault("approval_basis", "Owner request: synthetic fixture pages.")
        kwargs.setdefault("date", "2026-10-22")
        return cast(
            AdmissionResult,
            admit_paths.admit(
                pr_worktree=self.pr, paths=list(paths), private_repo=self.authority,
                scratch_root=self.tmp, **kwargs,
            ),
        )  # The single-admission helper returns its declared result shape.

    def record(self, relative: str) -> dict:
        returned: dict[str, Any] = json.loads((self.authority / relative).read_text(encoding="utf-8"))
        return returned

    def remote_main(self) -> str:
        return git(self.remote, "rev-parse", "main")

    def worktree(self, slug: str, *, base: str | None = None) -> Path:
        path = self.tmp / f"pr-{slug}"
        branch = f"docs/{slug}-20261022"
        git(self.pr, "worktree", "add", "-q", "-b", branch, str(path), base or self.base)
        return path

    def add_pr_path(self, worktree: Path, relative: str, content: str) -> str:
        write(worktree, relative, content)
        policy = json.loads((worktree / admit_paths.POLICY).read_text(encoding="utf-8"))
        policy["include_paths"] = sorted(set(policy["include_paths"]) | {relative})
        write(worktree, admit_paths.POLICY, admit_paths._canonical_profile_bytes(policy).decode("utf-8"))
        git(worktree, "add", relative, admit_paths.POLICY)
        git(worktree, "commit", "-qm", f"add {relative} and publication entry")
        return hashlib.sha256(content.encode("utf-8")).hexdigest()


class AdmitPathsTest(unittest.TestCase):
    def test_documentation_path_end_to_end(self) -> None:
        fixture = _Fixture(self)
        digest = fixture.add("docs/new-page.md", "# New page\n")
        write(fixture.authority, "src/unrelated.c", "int unrelated = 1; /* another session's edit */\n")
        remote_before = fixture.remote_main()

        result = fixture.admit("docs/new-page.md", assisted_by="Test Tool (test-model)")

        self.assertEqual(result["base"], fixture.base, "default base is merge-base(HEAD, origin/main)")
        admission_path = "docs/provenance/admissions/admission-new-pages-2026-10-22.json"
        self.assertEqual(result["records"][0], admission_path)
        admission = fixture.record(admission_path)
        self.assertEqual(admission, {
            "approval_basis": "Owner request: synthetic fixture pages.",
            "kind": "admission-authority",
            "reviewed_new_paths": [
                {"classification": "reviewed_documentation", "path": "docs/new-page.md", "sha256": digest},
            ],
            "schema_version": 1,
        })
        raw = (fixture.authority / admission_path).read_bytes()
        self.assertEqual(raw, admit_paths._canonical(admission), "records are sorted-key, LF-terminated JSON")

        base_policy = git(fixture.pr, "show", f"{fixture.base}:assets/public_source_profile.json") + "\n"
        candidate_policy, _ = admit_paths._candidate_policy(base_policy.encode(), {"docs/new-page.md"})
        # One V4 delta and no nested V1/V2 record (#1673): it binds the new file's origin claim.
        record = result["records"][1]
        self.assertEqual(result["policy_delta_record"], record)
        self.assertEqual(len(result["records"]), 2)
        self.assertEqual(fixture.record(record), {
            "exclude_added": [], "exclude_removed": [],
            "include_added": [{"path": "docs/new-page.md", "binding": "claim", "claim": {
                "classification": "reviewed_documentation", "record_id": None, "record_classification": None,
                "upstream": None, "upstream_revision": None, "upstream_license": None,
            }}],
            "include_removed": [],
            "kind": "policy-delta-authority", "rule_changes": [], "schema_version": 4,
        })
        allowed = assert_policy_delta(self, fixture, record, baseline=base_policy.encode(), candidate=candidate_policy,
                                  files={"docs/new-page.md": b"# New page\n"})
        self.assertEqual(allowed["include_added"], ["docs/new-page.md"])
        # The name the attestation derives from the admission commit is the stored file's name.
        self.assertEqual(
            verifier.policy_delta_key_v4(repo=fixture.pr, base_rev=fixture.base,
                                         candidate_rev=result["admission_commit"]),
            Path(record).stem,
        )

        # The admission commit is the base plus the path, its profile entry and
        # regenerated controls -- nothing else from the pull request.
        branch = result["admit_branch"]
        self.assertEqual(branch, "admit/new-pages-2026-10-22")
        changed = git(fixture.pr, "diff", "--name-only", fixture.base, branch).splitlines()
        self.assertEqual(sorted(changed), sorted([
            "docs/new-page.md", "assets/public_source_profile.json",
            "assets/public_provenance_ledger.json", "PUBLIC_EXPORT.json",
        ]))
        self.assertEqual(git(fixture.pr, "show", f"{branch}:assets/public_source_profile.json").encode() + b"\n",
                         candidate_policy)
        # The branch carries the committed claims form (#1673): the merge adds the new entry
        # and rewrites nothing else. The bytes stay bound by the private admission record.
        ledger = json.loads(git(fixture.pr, "show", f"{branch}:assets/public_provenance_ledger.json"))
        self.assertTrue(provenance_ledger.is_claims_ledger(ledger))
        self.assertNotIn("admission", ledger)
        entry = next(entry for entry in ledger["entries"] if entry["path"] == "docs/new-page.md")
        self.assertEqual(entry["classification"], "reviewed_documentation")
        self.assertNotIn("sha256", entry)
        admission_digest = fixture.record(result["records"][0])["reviewed_new_paths"][0]["sha256"]
        self.assertEqual(admission_digest, digest)
        self.assertIn("Assisted-by: Test Tool (test-model)", git(fixture.pr, "log", "-1", "--format=%B", branch))
        self.assertNotIn("Signed-off-by", git(fixture.pr, "log", "-2", "--format=%B", branch))

        # Only the two records were committed in the authority checkout; the
        # unrelated edit stays uncommitted and nothing was pushed.
        self.assertEqual(sorted(git(fixture.authority, "show", "--name-only", "--format=", "HEAD").splitlines()),
                         sorted(result["records"]))
        self.assertEqual(git(fixture.authority, "status", "--porcelain"), "M src/unrelated.c")
        self.assertEqual(fixture.remote_main(), remote_before)
        self.assertFalse(result["pushed"])

        steps = admit_paths.remaining_steps(result)
        self.assertIn("push origin main", steps[0])
        # One refresh on the pull request's own branch: no admit-branch merge, no admission commit as its base.
        self.assertIn("provenance_refresh.py --trusted-ledger", steps[1])
        self.assertNotIn("merge --no-edit", " ".join(steps))
        self.assertNotIn("--base", " ".join(steps))
        self.assertEqual(len(steps), 4)
        self.assertNotIn(str(fixture.tmp / "nakagawa-admit-"), " ".join(steps))
        self.assertEqual([p for p in fixture.tmp.iterdir() if p.name.startswith("nakagawa-admit-")], [],
                         "the scratch candidate is removed")

    def test_admission_commit_merges_into_the_pull_request(self) -> None:
        fixture = _Fixture(self)
        fixture.add("docs/new-page.md", "# New page\n")
        fixture.add("docs/guide.md", "# Guide\n\nEdited in the same pull request.\n")
        result = fixture.admit("docs/new-page.md")
        git(fixture.pr, "merge", "-q", "--no-edit", result["admit_branch"])
        self.assertEqual(git(fixture.pr, "merge-base", "HEAD", result["admission_commit"]),
                         result["admission_commit"], "the refresh base is an ancestor of the merged head")

    def test_push_only_when_asked(self) -> None:
        fixture = _Fixture(self)
        fixture.add("docs/new-page.md", "# New page\n")
        result = fixture.admit("docs/new-page.md", push=True)
        self.assertTrue(result["pushed"])
        self.assertEqual(fixture.remote_main(), result["private_commit"])
        self.assertNotIn("push origin main", " ".join(admit_paths.remaining_steps(result)))

    def test_a_refused_private_commit_leaves_the_authority_clean(self) -> None:
        """A commit-msg hook that refuses the private commit leaves nothing written or staged (audit F-54c608e5)."""
        fixture = _Fixture(self)
        fixture.add("docs/new-page.md", "# New page\n")
        hooks = fixture.tmp / "refusing-hooks"
        hooks.mkdir()
        hook = hooks / "commit-msg"
        hook.write_text("#!/bin/sh\necho 'refused by the test hook' >&2\nexit 1\n", encoding="utf-8", newline="\n")
        os.chmod(hook, 0o755)
        git(fixture.authority, "config", "core.hooksPath", hooks.as_posix())
        before = git(fixture.authority, "rev-parse", "HEAD")
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("docs/new-page.md")
        self.assertEqual(caught.exception.code, "GIT_ERROR")
        self.assertEqual(git(fixture.authority, "rev-parse", "HEAD"), before)
        self.assertEqual(git(fixture.authority, "status", "--porcelain", "--untracked-files=all"), "",
                         "no record is left written or staged")
        self.assertEqual(git(fixture.pr, "branch", "--list", "admit/*"), "")

        git(fixture.authority, "config", "--unset", "core.hooksPath")
        result = fixture.admit("docs/new-page.md")
        self.assertNotEqual(result["private_commit"], before, "the next run is not stopped by AUTHORITY_DIRTY")

    def test_a_failed_push_keeps_the_committed_admission_and_its_branch(self) -> None:
        """The private commit exists once the push runs, so a push failure removes nothing (audit F-81f277c0)."""
        fixture = _Fixture(self)
        fixture.add("docs/new-page.md", "# New page\n")
        git(fixture.authority, "remote", "set-url", "origin", (fixture.tmp / "missing.git").as_posix())
        before = git(fixture.authority, "rev-parse", "HEAD")
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("docs/new-page.md", push=True)
        self.assertEqual(caught.exception.code, "PRIVATE_PUSH_FAILED")
        committed = git(fixture.authority, "rev-parse", "HEAD")
        self.assertNotEqual(committed, before, "the private records are committed")
        self.assertIn(committed[:12], str(caught.exception))
        branches = git(fixture.pr, "branch", "--list", "admit/*")
        self.assertNotEqual(branches, "", "the admission branch is kept")
        self.assertIn(branches.strip(" *+"), str(caught.exception))

    def test_a_test_the_class_rule_admits_needs_no_admission(self) -> None:
        """Naming such a test would file the delta under a name the attestation does not look up.

        Failing-before: the command went on to ask for the test's exact private record."""
        fixture = _Fixture(self)
        fixture.add("tools/test_widget_rule.py", test_provenance_ledger.RULE_GOOD_PY.decode("utf-8"))
        before = git(fixture.authority, "rev-parse", "HEAD")
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("tools/test_widget_rule.py")
        self.assertEqual(caught.exception.code, "ADMISSION_NOT_NEEDED")
        self.assertEqual(git(fixture.authority, "rev-parse", "HEAD"), before)
        self.assertEqual(git(fixture.pr, "branch", "--list", "admit/*"), "")

    def test_new_forms_titles_and_packages_need_no_admission(self):
        for path, raw in test_provenance_ledger.DeclarationRuleTests.FILES.items():
            with self.subTest(path=path):
                fixture = _Fixture(self)
                fixture.add(path, raw.decode() + "\n")
                with self.assertRaises(AdmitError) as caught:
                    fixture.admit(path)
                self.assertEqual(caught.exception.code, "ADMISSION_NOT_NEEDED")

    def test_a_page_the_documentation_class_rule_admits_needs_no_admission(self) -> None:
        """The same for a new page the documentation class rule covers (#3275). A page it refuses,
        such as one the index does not list (``test_documentation_path_end_to_end``), keeps the
        per-path admission.

        Failing-before: the command admitted the page under a name the attestation never looks up."""
        fixture = _Fixture(self)
        page = "docs/WIDGET_GUIDE.md"
        fixture.add(page, test_provenance_ledger.RULE_GOOD_MD.decode("utf-8"))
        fixture.add("docs/README.md", "# Documentation\n\n| Document | Status | Purpose |\n| --- | --- | --- |\n"
                                      "| `WIDGET_GUIDE.md` | CURRENT | Widget guide |\n")
        before = git(fixture.authority, "rev-parse", "HEAD")
        with self.assertRaises(AdmitError) as caught:
            fixture.admit(page, assisted_by="Test Tool (test-model)")
        self.assertEqual(caught.exception.code, "ADMISSION_NOT_NEEDED")
        self.assertIn("documentation page", str(caught.exception))
        self.assertEqual(git(fixture.authority, "rev-parse", "HEAD"), before)
        self.assertEqual(git(fixture.pr, "branch", "--list", "admit/*"), "")

    def test_implementation_path_needs_an_existing_record(self) -> None:
        fixture = _Fixture(self)
        fixture.add("src/rt/new.c", "// SPDX-License-Identifier: GPL-3.0-or-later\nint fresh(void);\n")
        before = git(fixture.authority, "rev-parse", "HEAD")
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("src/rt/new.c")
        self.assertEqual(caught.exception.code, "PROVENANCE_UNRESOLVED")
        self.assertEqual(git(fixture.authority, "rev-parse", "HEAD"), before)
        self.assertEqual(git(fixture.authority, "status", "--porcelain", "--", "docs"), "")
        self.assertEqual(git(fixture.pr, "branch", "--list", "admit/*"), "")

    def test_implementation_path_with_record_cites_it(self) -> None:
        record = {"id": "PROV-NEW", "classification": "project-authored-independent",
                  "evidence_tier": "H", "paths": ["src/rt/new.c"]}
        fixture = _Fixture(self, records=[record])
        fixture.add("src/rt/new.c", "// SPDX-License-Identifier: GPL-3.0-or-later\nint fresh(void);\n")
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("src/rt/new.c")
        self.assertEqual(caught.exception.code, "ADMISSION_AUTHORITY_INCOMPLETE")

        origin = {"origin_kind": "authored_from_scratch", "origin": "Project-authored synthetic file.",
                  "license": "GPL-3.0-or-later"}
        result = fixture.admit("src/rt/new.c", origins={"src/rt/new.c": origin})
        statement = fixture.record(result["records"][0])["reviewed_new_paths"][0]
        self.assertEqual(statement["classification"], "project_authored_attested")
        self.assertEqual(statement["record_id"], "PROV-NEW")
        self.assertEqual({key: statement[key] for key in origin}, origin)

    def test_refusals_leave_nothing_behind(self) -> None:
        fixture = _Fixture(self)
        fixture.add("docs/new-page.md", "# New page\n")
        cases: dict[str, dict[str, object]] = {
            "ADMISSION_PATH_EXISTING": dict(paths=["docs/guide.md"]),
            "ADMISSION_PATH_EXCLUDED": dict(paths=["docs/private-notes.md"]),
            "ADMIT_PATH_MISSING": dict(paths=["docs/absent.md"]),
            "ADMISSION_PATH_FORBIDDEN": dict(paths=["PUBLIC_EXPORT.json"]),
            "ADMIT_PATH_NOT_EXACT": dict(paths=["docs/*.md"]),
            "ADMISSION_BASIS_REQUIRED": dict(paths=["docs/new-page.md"], approval_basis=" "),
        }
        write(fixture.pr, "docs/private-notes.md", "private\n")
        git(fixture.pr, "add", "docs/private-notes.md")
        git(fixture.pr, "commit", "-qm", "excluded file")
        for code, case in cases.items():
            with self.subTest(code=code):
                paths = cast(list[str], case.pop("paths"))  # Each case fixture supplies a string path list.
                with self.assertRaises(AdmitError) as caught:
                    fixture.admit(*paths, **case)
                self.assertEqual(caught.exception.code, code)
        self.assertEqual(git(fixture.authority, "status", "--porcelain", "--", "docs"), "")

        write(fixture.pr, "docs/new-page.md", "# Edited but not committed\n")
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("docs/new-page.md")
        self.assertEqual(caught.exception.code, "ADMIT_PATH_UNCOMMITTED")

    def test_base_must_be_an_ancestor(self) -> None:
        fixture = _Fixture(self)
        fixture.add("docs/new-page.md", "# New page\n")
        git(fixture.pr, "checkout", "-q", "main")
        fixture.add("docs/other.md", "# Elsewhere\n")
        unrelated = git(fixture.pr, "rev-parse", "HEAD")
        git(fixture.pr, "checkout", "-q", "docs/new-pages-20261022")
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("docs/new-page.md", base=unrelated)
        self.assertEqual(caught.exception.code, "TRUSTED_BASE_NOT_ANCESTOR")

    def test_rerun_with_identical_records_is_refused_only_by_the_branch(self) -> None:
        fixture = _Fixture(self)
        fixture.add("docs/new-page.md", "# New page\n")
        fixture.admit("docs/new-page.md")
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("docs/new-page.md")
        self.assertEqual(caught.exception.code, "ADMIT_BRANCH_EXISTS")
        git(fixture.pr, "branch", "-q", "-D", "admit/new-pages-2026-10-22")
        before = git(fixture.authority, "rev-parse", "HEAD")
        result = fixture.admit("docs/new-page.md")
        self.assertEqual(result["private_commit"], before, "identical records are reused, not recommitted")

        with self.assertRaises(AdmitError) as caught:
            git(fixture.pr, "branch", "-q", "-D", "admit/new-pages-2026-10-22")
            fixture.admit("docs/new-page.md", approval_basis="A different decision.")
        self.assertEqual(caught.exception.code, "ADMISSION_RECORD_CONFLICT")
        self.assertEqual(git(fixture.pr, "branch", "--list", "admit/*"), "", "a refused admission leaves no branch")

    def test_rekey_after_another_admission_lands(self) -> None:
        """A lands first. B's V4 delta still holds on the new main; a pre-V4 admission re-keys once."""
        fixture = _Fixture(self)
        fixture.add("docs/b.md", "# B\n")
        first = fixture.admit("docs/b.md")

        git(fixture.pr, "checkout", "-q", "-b", "docs/a-page-20261022", fixture.base)
        fixture.add("docs/a.md", "# A\n")
        landed = fixture.admit("docs/a.md", approval_basis="Owner request: page A.")
        git(fixture.pr, "checkout", "-q", "main")
        git(fixture.pr, "merge", "-q", "--ff-only", landed["admit_branch"])
        new_main = git(fixture.pr, "rev-parse", "HEAD")
        git(fixture.pr, "update-ref", "refs/remotes/origin/main", new_main)
        git(fixture.pr, "checkout", "-q", "docs/new-pages-20261022")
        git(fixture.pr, "merge", "-q", "--no-edit", "main")

        with self.assertRaises(AdmitError) as caught:
            fixture.admit("docs/b.md", rekey=True)
        self.assertEqual(caught.exception.code, "REKEY_BASIS_REJECTED")
        admission = fixture.authority / first["records"][0]
        recorded = admission.read_bytes()
        private_before = git(fixture.authority, "rev-parse", "HEAD")

        # B's V4 delta from before A landed already approves B's change on the new main.
        main_policy = (git(fixture.pr, "show", f"{new_main}:assets/public_source_profile.json") + "\n").encode()
        union_policy, _ = admit_paths._candidate_policy(main_policy, {"docs/b.md"})
        assert_policy_delta(self, fixture, first["policy_delta_record"], baseline=main_policy, candidate=union_policy,
                        files={"docs/b.md": b"# B\n"})

        result = fixture.admit("docs/b.md", rekey=True, approval_basis=None)

        self.assertEqual(result["base"], new_main)
        self.assertEqual(result["records"], first["records"], "the same decision and the same V4 delta")
        self.assertEqual(admission.read_bytes(), recorded)
        self.assertEqual(git(fixture.authority, "rev-parse", "HEAD"), private_before, "nothing new to record")
        self.assertEqual(len(list((fixture.authority / admit_paths.ADMISSIONS).iterdir())), 2)
        self.assertNotEqual(result["candidate_policy_sha256"], first["candidate_policy_sha256"])
        self.assertEqual(result["admit_branch"], f"admit/new-pages-2026-10-22-{new_main[:8]}")
        git(fixture.pr, "merge", "-q", "--no-edit", result["admit_branch"])

        # An admission recorded before V4 deltas existed has no V4 file: the re-key writes it, once.
        git(fixture.authority, "rm", "-q", first["policy_delta_record"])
        git(fixture.authority, "commit", "-qm", "an admission from before V4 deltas")
        git(fixture.pr, "branch", "-q", "-D", result["admit_branch"])
        rekeyed = fixture.admit("docs/b.md", rekey=True, approval_basis=None)
        self.assertEqual(rekeyed["policy_delta_record"], first["policy_delta_record"])
        self.assertTrue((fixture.authority / rekeyed["policy_delta_record"]).is_file())
        self.assertIn("re-key", git(fixture.authority, "log", "-1", "--format=%s"))

        git(fixture.pr, "checkout", "-q", "-b", "docs/c-page-20261022", new_main)
        fixture.add("docs/c.md", "# C\n")
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("docs/c.md", rekey=True, approval_basis=None)
        self.assertEqual(caught.exception.code, "REKEY_ADMISSION_MISSING")

    def test_rekey_reuses_a_recorded_class_stricter_than_the_derived_one(self) -> None:
        """A reviewer's recorded class and record id are the decision; a re-key matches on paths and bytes only."""
        record = {"id": "b-upstream-import", "classification": "upstream-third-party", "evidence_tier": "H",
                  "paths": ["docs/b.md"], "upstream": "a synthetic upstream"}
        fixture = _Fixture(self, records=[record])
        fixture.add("docs/b.md", "# B\n")
        first = fixture.admit("docs/b.md")
        admission = fixture.authority / first["records"][0]
        document = json.loads(admission.read_text(encoding="utf-8"))
        document["reviewed_new_paths"][0].update(
            classification="upstream_derived", record_id="b-upstream-import", origin_kind="third_party",
            origin="Byte-identical page from a synthetic upstream.", license="MIT")
        admission.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
        git(fixture.authority, "commit", "-qam", "reviewer: stricter class for docs/b.md")

        git(fixture.pr, "checkout", "-q", "-b", "docs/a-page-20261022", fixture.base)
        fixture.add("docs/a.md", "# A\n")
        landed = fixture.admit("docs/a.md", approval_basis="Owner request: page A.")
        git(fixture.pr, "checkout", "-q", "main")
        git(fixture.pr, "merge", "-q", "--ff-only", landed["admit_branch"])
        new_main = git(fixture.pr, "rev-parse", "HEAD")
        git(fixture.pr, "update-ref", "refs/remotes/origin/main", new_main)
        git(fixture.pr, "checkout", "-q", "docs/new-pages-20261022")
        git(fixture.pr, "merge", "-q", "--no-edit", "main")

        # A re-key never rewrites a V4 decision already recorded under the same name.
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("docs/b.md", rekey=True, approval_basis=None)
        self.assertEqual(caught.exception.code, "ADMISSION_RECORD_CONFLICT")
        # As an admission from before V4 (no V4 file), it re-keys from the recorded decision.
        git(fixture.authority, "rm", "-q", first["policy_delta_record"])
        git(fixture.authority, "commit", "-qm", "an admission from before V4 deltas")
        result = fixture.admit("docs/b.md", rekey=True, approval_basis=None)

        self.assertEqual(result["records"][0], first["records"][0], "the recorded decision is reused")
        self.assertEqual(json.loads(admission.read_text(encoding="utf-8")), document, "and left as recorded")
        self.assertEqual(result["base"], new_main)
        # The recorded third_party origin binds the import to its bytes; the claim names the record.
        (entry,) = fixture.record(result["policy_delta_record"])["include_added"]
        self.assertEqual((entry["binding"], entry["sha256"]), ("bytes", hashlib.sha256(b"# B\n").hexdigest()))
        self.assertEqual(entry["claim"]["record_id"], "b-upstream-import")

    def test_cli_prints_the_remaining_steps(self) -> None:
        fixture = _Fixture(self)
        fixture.add("docs/new-page.md", "# New page\n")
        out = io.StringIO()
        with mock.patch.object(admit_paths.tempfile, "tempdir", str(fixture.tmp)), contextlib.redirect_stdout(out):
            code = admit_paths.main([
                str(fixture.pr), "docs/new-page.md", "--approval-basis", "Owner request.",
                "--private-repo", str(fixture.authority), "--date", "2026-10-22",
            ])
        self.assertEqual(code, 0)
        text = out.getvalue()
        self.assertIn("docs/new-page.md: reviewed_documentation", text)
        self.assertIn("Left to do, in order:", text)
        self.assertIn("1. git -C", text)

    def test_default_slug(self) -> None:
        self.assertEqual(admit_paths.default_slug("docs/recomp-fyi-listing-20261022", [".recomp.json"]),
                         "recomp-fyi-listing")
        self.assertEqual(admit_paths.default_slug("feat/brand-mark-2026-10-21", ["x"]), "brand-mark")
        self.assertEqual(admit_paths.default_slug("", [".recomp.json"]), "recomp-json")


class BatchAdmitPathsTest(unittest.TestCase):
    DATE = "2026-10-22"

    @staticmethod
    def profile_union(base_policy: bytes, paths: set[str]) -> bytes:
        document = json.loads(base_policy.decode("utf-8"))
        document["include_paths"] = sorted(set(document["include_paths"]) | paths)
        document["exclude_paths"] = sorted(set(document["exclude_paths"]))
        return (json.dumps(document, indent=2, ensure_ascii=False) + "\n").encode("utf-8")

    def entry(self, worktree: Path, path: str, slug: str, *, approval: bool = True) -> dict:
        entry = {"pr_worktree": str(worktree), "paths": [path], "slug": slug}
        if approval:
            entry["approval_basis"] = f"Owner decision: {slug}."
        return entry

    def verify_delta(
        self, fixture: _Fixture, *, baseline: bytes, candidate: bytes, path: str, record: str,
    ) -> None:
        """The entry's V4 delta approves exactly its own path, on the given base."""
        allowed = assert_policy_delta(self, fixture, record, baseline=baseline, candidate=candidate,
                                  files={path: f"# {Path(path).stem}\n".encode()})
        self.assertEqual(allowed, {"exclude_added": [], "exclude_removed": [], "include_added": [path],
                                   "include_removed": [], "rule_changes": []})

    def test_two_and_three_entry_batches_write_one_v4_delta_each_valid_in_any_order(self) -> None:
        for count in (2, 3):
            with self.subTest(count=count):
                fixture = _Fixture(self)
                entries = []
                entry_paths = []
                for index in range(count):
                    slug = f"batch-{count}-{index}"
                    relative = f"docs/{slug}.md"
                    pr = fixture.worktree(slug)
                    fixture.add_pr_path(pr, relative, f"# {slug}\n")
                    entries.append(self.entry(pr, relative, slug))
                    entry_paths.append(relative)

                result = admit_paths.admit_batch(
                    batch=entries, private_repo=fixture.authority, base=fixture.base,
                    date=self.DATE, scratch_root=fixture.tmp,
                )
                self.assertEqual(result["delta_count"], count)
                self.assertEqual([delta["paths"] for delta in result["deltas"]], [[path] for path in entry_paths])
                admissions = sorted((fixture.authority / admit_paths.ADMISSIONS).glob("*.json"))
                self.assertEqual(len(admissions), count)
                committed_paths = git(fixture.authority, "show", "--format=", "--name-only", "HEAD").splitlines()
                self.assertEqual(set(committed_paths), set(result["records"]))
                self.assertEqual(len(result["records"]), 2 * count, "one admission and one V4 delta per entry")
                self.assertEqual(git(fixture.authority, "status", "--porcelain"), "")

                # Each delta holds on every base the others' landings can produce.
                base_policy = git_bytes(fixture.pr, "show", f"{fixture.base}:{admit_paths.POLICY}")
                for index, delta in enumerate(result["deltas"]):
                    others = [path for other, path in enumerate(entry_paths) if other != index]
                    for mask in range(1 << len(others)):
                        landed = {others[bit] for bit in range(len(others)) if mask & (1 << bit)}
                        baseline = base_policy if not landed else self.profile_union(base_policy, landed)
                        with self.subTest(entry=index, landed=sorted(landed)):
                            self.verify_delta(
                                fixture, baseline=baseline,
                                candidate=self.profile_union(base_policy, landed | {entry_paths[index]}),
                                path=entry_paths[index], record=delta["record"],
                            )

                for entry_result in result["entries"]:
                    admission = json.loads((fixture.authority / entry_result["records"][0]).read_text())
                    self.assertEqual(
                        [statement["path"] for statement in admission["reviewed_new_paths"]],
                        entry_result["paths"],
                    )

    def test_two_entry_batches_merge_in_both_orders_with_canonical_profiles(self) -> None:
        for order in ((0, 1), (1, 0)):
            with self.subTest(order=order):
                self._land_two_entry_batch(order, "merge")

    def test_two_entry_batches_squash_cherry_pick_and_rebase_in_both_orders(self) -> None:
        """The desk lands with ``merge --squash`` and ``cherry-pick``; neither sets ``MERGE_HEAD``.

        Two adjacent new paths make Git conflict on the profile in every mode, and the merge
        tool reads the three sides from the index stages Git leaves for it."""
        for mode in ("squash", "cherry-pick", "rebase"):
            for order in ((0, 1), (1, 0)):
                with self.subTest(mode=mode, order=order):
                    self._land_two_entry_batch(order, mode)

    def _land_two_entry_batch(self, order: tuple[int, int], mode: str) -> None:
        fixture = _Fixture(self)
        git(fixture.pr, "checkout", "-q", "main")
        base_document = json.loads(git_bytes(fixture.pr, "show", f"{fixture.base}:{admit_paths.POLICY}"))
        base_document["exclude_paths"] = ["docs/private-z.md", "docs/private-a.md"]
        write(
            fixture.pr, admit_paths.POLICY,
            json.dumps(base_document, indent=2, ensure_ascii=False) + "\n",
        )
        git(fixture.pr, "add", admit_paths.POLICY)
        git(fixture.pr, "commit", "-qm", "make base exclusion order non-canonical")
        fixture.base = git(fixture.pr, "rev-parse", "HEAD")
        git(fixture.pr, "update-ref", "refs/remotes/origin/main", fixture.base)
        paths = ["docs/order-a.md", "docs/order-b.md"]
        slugs = ["order-a", "order-b"]
        prs = [fixture.worktree(slug) for slug in slugs]
        for index in range(2):
            fixture.add_pr_path(prs[index], paths[index], f"# {slugs[index]}\n")
        batch = admit_paths.admit_batch(
            batch=[self.entry(prs[i], paths[i], slugs[i]) for i in range(2)],
            private_repo=fixture.authority, base=fixture.base, date=self.DATE,
            scratch_root=fixture.tmp,
        )

        landing = fixture.worktree(f"landing-{order[0]}-{order[1]}")
        first_commit = git(prs[order[0]], "rev-parse", "HEAD")
        second_commit = git(prs[order[1]], "rev-parse", "HEAD")
        git(landing, "merge", "--ff-only", first_commit)
        first_policy = git_bytes(landing, "show", f"HEAD:{admit_paths.POLICY}")
        env = {**os.environ, **GIT_ENV}
        if mode == "rebase":
            # The second pull request's branch replayed onto the first: ours is the
            # landed side, theirs the commit being replayed.
            git(landing, "checkout", "-q", "--detach", second_commit)
            command = ["git", "rebase", first_commit]
        else:
            command = {
                "merge": ["git", "merge", "--no-commit", "--no-ff", second_commit],
                "squash": ["git", "merge", "--squash", "--no-commit", second_commit],
                "cherry-pick": ["git", "cherry-pick", "--no-commit", second_commit],
            }[mode]
        self.assertEqual(git(prs[order[1]], "rev-list", "--count", f"{fixture.base}..{second_commit}"), "1")
        merge = subprocess.run(command, cwd=landing, env=env, capture_output=True, check=False)
        self.assertTrue(merge.returncode in (0, 1), merge.stderr.decode("utf-8", errors="replace"))
        if mode == "merge":
            git(landing, "rev-parse", "--verify", "MERGE_HEAD")
        else:
            self.assertNotEqual(git(landing, "ls-files", "--unmerged", "--", admit_paths.POLICY), "")
            self.assertNotEqual(
                subprocess.run(["git", "rev-parse", "--verify", "-q", "MERGE_HEAD"], cwd=landing, env=env,
                               capture_output=True, check=False).returncode, 0,
                "this mode sets no MERGE_HEAD",
            )
        admit_paths.merge_profile(landing)
        git(landing, "add", admit_paths.POLICY)
        if mode == "rebase":
            subprocess.run(["git", "-c", "core.editor=true", "rebase", "--continue"], cwd=landing,
                           env=env, check=True, capture_output=True)
        else:
            git(landing, "commit", "-qm", "merge path-adding PR")

        base_policy = git_bytes(fixture.pr, "show", f"{fixture.base}:{admit_paths.POLICY}")
        expected_profile = self.profile_union(base_policy, set(paths))
        actual_profile = git_bytes(landing, "show", f"HEAD:{admit_paths.POLICY}")
        self.assertEqual(actual_profile, expected_profile)
        # The second PR's own V4 delta, issued against the old base, approves the merge.
        second = next(delta for delta in batch["deltas"] if delta["paths"] == [paths[order[1]]])
        self.verify_delta(
            fixture, baseline=first_policy, candidate=expected_profile,
            path=paths[order[1]], record=second["record"],
        )

    def test_rebase_continue_ignores_inherited_git_editor(self) -> None:
        """An inherited GIT_EDITOR (such as GIT_EDITOR=false) must not defeat rebase --continue."""
        repo = Path(self.enterContext(tempfile.TemporaryDirectory()))
        with mock.patch.dict(os.environ, {"GIT_EDITOR": "false", "GIT_SEQUENCE_EDITOR": "false"}):
            git(repo, "init", "-q", "-b", "main")
            write(repo, "note.txt", "base\n")
            git(repo, "add", "note.txt")
            git(repo, "commit", "-qm", "base")
            base = git(repo, "rev-parse", "HEAD")

            write(repo, "note.txt", "ours\n")
            git(repo, "add", "note.txt")
            git(repo, "commit", "-qm", "ours")

            git(repo, "checkout", "-q", "--detach", base)
            write(repo, "note.txt", "theirs\n")
            git(repo, "add", "note.txt")
            git(repo, "commit", "-qm", "theirs")

            env = {**os.environ, **GIT_ENV}
            rebase = subprocess.run(["git", "rebase", "main"], cwd=repo, env=env,
                                    capture_output=True, check=False)
            self.assertEqual(rebase.returncode, 1, rebase.stderr.decode("utf-8", errors="replace"))
            write(repo, "note.txt", "merged\n")
            git(repo, "add", "note.txt")
            subprocess.run(["git", "-c", "core.editor=true", "rebase", "--continue"], cwd=repo,
                           env=env, check=True, capture_output=True)
            self.assertEqual(git(repo, "show", "HEAD:note.txt"), "merged")

    def test_batch_has_no_entry_count_cap(self) -> None:
        five = [
            {"pr_worktree": "C:/temporary/pr", "paths": [f"docs/path-{index}.md"],
             "slug": f"path-{index}", "approval_basis": "Owner approved this synthetic path."}
            for index in range(5)
        ]
        self.assertEqual(len(admit_paths._batch_entries(five)), 5)

    def test_seven_entry_batch_lands_in_any_order_and_resume_records_nothing_new(self) -> None:
        fixture = _Fixture(self)
        paths = [f"docs/chain-{index}.md" for index in range(7)]
        slugs = [f"chain-{index}" for index in range(7)]
        prs = [fixture.worktree(slug) for slug in slugs]
        entries = []
        for index, pr in enumerate(prs):
            fixture.add_pr_path(pr, paths[index], f"# {slugs[index]}\n")
            entries.append(self.entry(pr, paths[index], slugs[index]))
        first = admit_paths.admit_batch(
            batch=entries, private_repo=fixture.authority, base=fixture.base, date=self.DATE,
            scratch_root=fixture.tmp,
        )
        self.assertEqual(first["delta_count"], 7)

        base_policy = git_bytes(fixture.pr, "show", f"{fixture.base}:{admit_paths.POLICY}")
        landing = fixture.worktree("landed-chain")
        landed = set(paths[:3])
        for index in range(3):
            git(landing, "checkout", first["entries"][index]["admit_branch"], "--", paths[index])
        write(landing, admit_paths.POLICY, self.profile_union(base_policy, landed).decode("utf-8"))
        git(landing, "add", *paths[:3], admit_paths.POLICY)
        git(landing, "commit", "-qm", "land three admitted paths")
        new_base = git(landing, "rev-parse", "HEAD")
        git(landing, "update-ref", "refs/remotes/origin/main", new_base)
        new_base_policy = git_bytes(landing, "show", f"{new_base}:{admit_paths.POLICY}")

        # The four waiting deltas hold on the new base in any order: no re-key.
        remaining_order = list(reversed(range(3, 7)))
        prefix: set[str] = set()
        for index in remaining_order:
            baseline = new_base_policy if not prefix else self.profile_union(new_base_policy, prefix)
            self.verify_delta(
                fixture, baseline=baseline, candidate=self.profile_union(new_base_policy, prefix | {paths[index]}),
                path=paths[index], record=first["deltas"][index]["record"],
            )
            prefix.add(paths[index])

        resume_entries = []
        for index in remaining_order:
            slug = slugs[index]
            pr = fixture.worktree(f"resume-{slug}", base=new_base)
            git(pr, "checkout", first["entries"][index]["admit_branch"], "--", paths[index])
            write(pr, admit_paths.POLICY, self.profile_union(new_base_policy, {paths[index]}).decode("utf-8"))
            git(pr, "add", paths[index], admit_paths.POLICY)
            git(pr, "commit", "-qm", f"merge updated base for {slug}")
            resume_entries.append(self.entry(pr, paths[index], slug, approval=False))

        batch_file = fixture.tmp / "remaining.json"
        batch_file.write_text(json.dumps(resume_entries, indent=2) + "\n", encoding="utf-8")
        private_before = git(fixture.authority, "rev-parse", "HEAD")
        output = io.StringIO()
        with mock.patch.object(admit_paths.tempfile, "tempdir", str(fixture.tmp)), contextlib.redirect_stdout(output):
            code = admit_paths.main([
                "--batch-resume", str(batch_file), "--private-repo", str(fixture.authority),
                "--base", new_base, "--date", self.DATE,
            ])
        self.assertEqual(code, 0)
        self.assertIn("re-issued V4 deltas for 4 pull requests", output.getvalue())
        self.assertEqual(len(list((fixture.authority / admit_paths.ADMISSIONS).glob("*.json"))), 7)
        self.assertEqual(git(fixture.authority, "rev-parse", "HEAD"), private_before,
                         "the V4 deltas re-derived on the new base are the ones already recorded")

    def test_overlapping_batch_paths_are_rejected_before_mutation(self) -> None:
        fixture = _Fixture(self)
        fixture.add("docs/shared.md", "# Shared\n")
        before = git(fixture.authority, "rev-parse", "HEAD")
        entries = [
            self.entry(fixture.pr, "docs/shared.md", "shared-a"),
            self.entry(fixture.pr, "docs/shared.md", "shared-b"),
        ]
        with self.assertRaises(AdmitError) as caught:
            admit_paths.admit_batch(batch=entries, private_repo=fixture.authority, base=fixture.base)
        self.assertEqual(caught.exception.code, "BATCH_PATH_OVERLAP")
        self.assertEqual(git(fixture.authority, "rev-parse", "HEAD"), before)
        self.assertEqual(git(fixture.authority, "status", "--porcelain"), "")

    def test_merge_profile_refuses_non_path_field_changes(self) -> None:
        fixture = _Fixture(self)
        ours = fixture.worktree("profile-ours")
        fixture.add_pr_path(ours, "docs/ours.md", "# Ours\n")
        theirs = fixture.worktree("profile-theirs")
        fixture.add_pr_path(theirs, "docs/theirs.md", "# Theirs\n")
        theirs_policy = json.loads((theirs / admit_paths.POLICY).read_text(encoding="utf-8"))
        theirs_policy["build_mode"] = "PUBLIC_SAFE=0"
        write(theirs, admit_paths.POLICY, admit_paths._canonical_profile_bytes(theirs_policy).decode("utf-8"))
        git(theirs, "add", admit_paths.POLICY)
        git(theirs, "commit", "-qm", "change a non-path profile field")
        merge = subprocess.run(
            ["git", "merge", "--no-commit", "--no-ff", git(theirs, "rev-parse", "HEAD")],
            cwd=ours, env={**os.environ, **GIT_ENV}, capture_output=True, check=False,
        )
        self.assertIn(merge.returncode, (0, 1))
        with self.assertRaises(AdmitError) as caught:
            admit_paths.merge_profile(ours)
        self.assertEqual(caught.exception.code, "MERGE_PROFILE_NON_PATH_FIELD_CHANGED")
        git(ours, "merge", "--abort")

    def test_merge_profile_keeps_a_path_the_other_side_moved_or_removed(self) -> None:
        # main publishes an excluded path and drops an included one while the pull
        # request adds its own: a union of each list would keep the path in both lists
        # and bring the dropped one back.
        fixture = _Fixture(self)
        ours = fixture.worktree("profile-ours")
        fixture.add_pr_path(ours, "docs/ours.md", "# Ours\n")
        theirs = fixture.worktree("profile-theirs")
        write(theirs, "docs/private-notes.md", "# Now public\n")
        policy = json.loads((theirs / admit_paths.POLICY).read_text(encoding="utf-8"))
        policy["exclude_paths"] = []
        policy["include_paths"] = sorted(
            (set(policy["include_paths"]) | {"docs/private-notes.md"}) - {"docs/guide.md"}
        )
        write(theirs, admit_paths.POLICY, admit_paths._canonical_profile_bytes(policy).decode("utf-8"))
        git(theirs, "rm", "-q", "docs/guide.md")
        git(theirs, "add", "docs/private-notes.md", admit_paths.POLICY)
        git(theirs, "commit", "-qm", "publish the notes and drop the guide")
        merge = subprocess.run(
            ["git", "merge", "--no-commit", "--no-ff", git(theirs, "rev-parse", "HEAD")],
            cwd=ours, env={**os.environ, **GIT_ENV}, capture_output=True, check=False,
        )
        self.assertIn(merge.returncode, (0, 1))
        admit_paths.merge_profile(ours)
        merged = json.loads((ours / admit_paths.POLICY).read_text(encoding="utf-8"))
        self.assertEqual(merged["exclude_paths"], [])
        self.assertIn("docs/private-notes.md", merged["include_paths"])
        self.assertIn("docs/ours.md", merged["include_paths"])
        self.assertNotIn("docs/guide.md", merged["include_paths"])
        git(ours, "merge", "--abort")

    def test_merge_profile_writes_nothing_when_the_ledger_refuses(self) -> None:
        """All or nothing: a ledger conflict leaves the profile unmerged too, as the merge left it."""
        fixture = _Fixture(self)
        git(fixture.pr, "checkout", "-q", "main")
        write(fixture.pr, admit_paths.LEDGER, admit_paths.provenance_ledger.claims_ledger_bytes(
            self._claims(("docs/guide.md", "reviewed_documentation"))).decode("utf-8"))
        git(fixture.pr, "add", admit_paths.LEDGER)
        git(fixture.pr, "commit", "-qm", "a claims ledger on the base")
        fixture.base = git(fixture.pr, "rev-parse", "HEAD")
        git(fixture.pr, "update-ref", "refs/remotes/origin/main", fixture.base)
        sides = {}
        for side, classification in (("ours", "reviewed_other"), ("theirs", "reviewed_configuration")):
            worktree = sides[side] = fixture.worktree(f"ledger-{side}")
            fixture.add_pr_path(worktree, f"docs/{side}.md", f"# {side}\n")
            write(worktree, admit_paths.LEDGER, admit_paths.provenance_ledger.claims_ledger_bytes(
                self._claims(("docs/guide.md", classification))).decode("utf-8"))
            git(worktree, "add", admit_paths.LEDGER)
            git(worktree, "commit", "-qm", f"{side} reclassifies the guide")
        ours = sides["ours"]
        subprocess.run(["git", "merge", "--no-commit", "--no-ff", git(sides["theirs"], "rev-parse", "HEAD")],
                       cwd=ours, env={**os.environ, **GIT_ENV}, capture_output=True, check=False)
        unmerged_before = git(ours, "ls-files", "--unmerged")
        self.assertIn(admit_paths.POLICY, unmerged_before)
        self.assertIn(admit_paths.LEDGER, unmerged_before)
        with self.assertRaises(AdmitError) as caught:
            admit_paths.merge_profile(ours)
        self.assertEqual(caught.exception.code, "MERGE_LEDGER_ENTRY_CONFLICT")
        self.assertEqual(git(ours, "ls-files", "--unmerged"), unmerged_before)
        git(ours, "merge", "--abort")

    def test_merge_profile_stages_nothing_when_a_later_write_fails(self) -> None:
        """A failed ledger write (a locked file) leaves the profile unmerged and unwritten too (audit F-4a576128)."""
        fixture = _Fixture(self)
        git(fixture.pr, "checkout", "-q", "main")
        write(fixture.pr, admit_paths.LEDGER, admit_paths.provenance_ledger.claims_ledger_bytes(
            self._claims(("docs/guide.md", "reviewed_documentation"))).decode("utf-8"))
        git(fixture.pr, "add", admit_paths.LEDGER)
        git(fixture.pr, "commit", "-qm", "a claims ledger on the base")
        fixture.base = git(fixture.pr, "rev-parse", "HEAD")
        git(fixture.pr, "update-ref", "refs/remotes/origin/main", fixture.base)
        sides = {}
        for side in ("ours", "theirs"):
            worktree = sides[side] = fixture.worktree(f"ledger-{side}")
            fixture.add_pr_path(worktree, f"docs/{side}.md", f"# {side}\n")
            write(worktree, admit_paths.LEDGER, admit_paths.provenance_ledger.claims_ledger_bytes(self._claims(
                ("docs/guide.md", "reviewed_documentation"), (f"docs/{side}.md", "reviewed_documentation"),
            )).decode("utf-8"))
            git(worktree, "add", admit_paths.LEDGER)
            git(worktree, "commit", "-qm", f"{side} records its page")
        ours = sides["ours"]
        subprocess.run(["git", "merge", "--no-commit", "--no-ff", git(sides["theirs"], "rev-parse", "HEAD")],
                       cwd=ours, env={**os.environ, **GIT_ENV}, capture_output=True, check=False)
        unmerged_before = git(ours, "ls-files", "--unmerged")
        self.assertIn(admit_paths.POLICY, unmerged_before)
        self.assertIn(admit_paths.LEDGER, unmerged_before)
        profile_before = (ours / admit_paths.POLICY).read_bytes()
        real_write = Path.write_bytes

        def locked_ledger(path: Path, data: bytes) -> int:
            if path.name == PurePosixPath(admit_paths.LEDGER).name:
                raise PermissionError(13, "locked by another process", str(path))
            return real_write(path, data)

        with mock.patch.object(Path, "write_bytes", locked_ledger), self.assertRaises(PermissionError):
            admit_paths.merge_profile(ours)
        self.assertEqual(git(ours, "ls-files", "--unmerged"), unmerged_before, "nothing was staged")
        self.assertEqual((ours / admit_paths.POLICY).read_bytes(), profile_before, "the profile is restored")
        admit_paths.merge_profile(ours)
        self.assertEqual(git(ours, "ls-files", "--unmerged"), "")
        git(ours, "merge", "--abort")

    @staticmethod
    def _ledger_sides(*documents: dict) -> list:
        raws = [(json.dumps(document, indent=2) + "\n").encode("utf-8") for document in documents]
        return [(label, (lambda raw=raw: raw)) for label, raw in zip(("base", "ours", "theirs"), raws, strict=True)]

    @staticmethod
    def _claims(*entries: tuple[str, str]) -> dict:
        return {
            "schema_version": provenance_ledger.CLAIMS_LEDGER_SCHEMA_VERSION,
            "generated_by": "tools/provenance_ledger.py",
            "entries": [
                {"path": path, "classification": classification,
                 "evidence": {"source": "documentation review", "statement": f"reviewed {path}"}}
                for path, classification in entries
            ],
        }

    def test_merged_ledger_is_the_three_way_merge_of_its_entries(self) -> None:
        base = self._claims(("docs/a.md", "reviewed_documentation"), ("docs/z.md", "reviewed_documentation"))
        ours = self._claims(("docs/a.md", "reviewed_documentation"), ("docs/m-ours.md", "reviewed_documentation"),
                            ("docs/z.md", "reviewed_documentation"))
        theirs = self._claims(("docs/a.md", "reviewed_other"), ("docs/m-theirs.md", "reviewed_documentation"))
        merged = json.loads(admit_paths._merged_ledger(self._ledger_sides(base, ours, theirs)))
        # Each side's addition stays, theirs' edit and theirs' removal win over ours' unchanged copy.
        self.assertEqual(
            [(entry["path"], entry["classification"]) for entry in merged["entries"]],
            [("docs/a.md", "reviewed_other"), ("docs/m-ours.md", "reviewed_documentation"),
             ("docs/m-theirs.md", "reviewed_documentation")],
        )
        # A side in the older hashed form merges by its claims.
        hashed = json.loads(json.dumps(base))
        hashed["schema_version"] = 1
        for entry in hashed["entries"]:
            entry["sha256"] = "0" * 64
        self.assertEqual(admit_paths._merged_ledger(self._ledger_sides(hashed, ours, theirs)),
                         admit_paths._merged_ledger(self._ledger_sides(base, ours, theirs)))
        # Swapping ours and theirs gives the same bytes.
        self.assertEqual(admit_paths._merged_ledger(self._ledger_sides(base, ours, theirs)),
                         admit_paths._merged_ledger(self._ledger_sides(base, theirs, ours)))

    def test_merged_ledger_refuses_what_it_cannot_merge(self) -> None:
        base = self._claims(("docs/a.md", "reviewed_documentation"))
        edited = self._claims(("docs/a.md", "reviewed_other"))
        other_edit = self._claims(("docs/a.md", "reviewed_configuration"))
        unevidenced = self._claims(("docs/a.md", "reviewed_documentation"))
        unevidenced["entries"][0]["evidence"] = {}
        field_changed = dict(edited, generated_by="something else")
        cases = {
            "MERGE_LEDGER_ENTRY_CONFLICT": self._ledger_sides(base, edited, other_edit),
            "MERGE_LEDGER_NON_ENTRY_FIELD_CHANGED": self._ledger_sides(base, base, field_changed),
            "MERGE_LEDGER_INPUT_INVALID": self._ledger_sides(base, base, unevidenced),
        }
        repeated = [(label, (lambda raw=raw: raw)) for label, raw in (
            ("base", b'{"entries": [], "entries": []}\n'), ("ours", b"{}\n"), ("theirs", b"{}\n"))]
        for code, sides in [*cases.items(), ("MERGE_LEDGER_INPUT_INVALID", repeated)]:
            with self.subTest(code=code):
                with self.assertRaises(AdmitError) as caught:
                    admit_paths._merged_ledger(sides)
                self.assertEqual(caught.exception.code, code)

    def test_merged_profile_refuses_a_repeated_key(self) -> None:
        """A side the verifier's strict JSON would refuse is not merged with its last key winning."""
        profile = b'{"include_paths": ["docs/a.md"], "exclude_paths": []}\n'
        smuggled = b'{"include_paths": ["docs/a.md"], "include_paths": ["docs/smuggled.md"], "exclude_paths": []}\n'
        sides = [(label, (lambda raw=raw: raw)) for label, raw in
                 (("base", profile), ("ours", profile), ("theirs", smuggled))]
        with self.assertRaises(AdmitError) as caught:
            admit_paths._merged_profile(sides)
        self.assertEqual(caught.exception.code, "MERGE_PROFILE_INPUT_INVALID")

    def test_v4_delta_verifies_and_legacy_nested_and_flat_deltas_remain_readable(self) -> None:
        fixture = _Fixture(self)
        fixture.add("docs/new-page.md", "# New page\n")
        result = fixture.admit("docs/new-page.md")
        baseline_policy = (git(fixture.pr, "show", f"{fixture.base}:{admit_paths.POLICY}") + "\n").encode()
        candidate_policy, _ = admit_paths._candidate_policy(baseline_policy, {"docs/new-page.md"})
        verified = assert_policy_delta(self, fixture, result["policy_delta_record"], baseline=baseline_policy,
                                   candidate=candidate_policy, files={"docs/new-page.md": b"# New page\n"})
        self.assertEqual(verified["include_added"], ["docs/new-page.md"])

        # Admissions from before #1673 left V1/V2 records in both layouts; the gate still reads them.
        v1 = admit_paths._canonical({
            "allowed_delta": {"exclude_added": [], "exclude_removed": [], "include_added": ["docs/new-page.md"],
                              "include_removed": [], "rule_changes": []},
            "baseline_policy_sha256": hashlib.sha256(baseline_policy).hexdigest(),
            "candidate_policy_sha256": hashlib.sha256(candidate_policy).hexdigest(),
            "kind": provenance_ledger.POLICY_DELTA_KIND,
            "schema_version": provenance_ledger.POLICY_DELTA_SCHEMA_VERSION,
        })
        candidate_sha = hashlib.sha256(candidate_policy).hexdigest()
        nested = fixture.authority / admit_paths.POLICY_DELTAS / candidate_sha / hashlib.sha256(baseline_policy).hexdigest()
        flat = fixture.authority / admit_paths.POLICY_DELTAS / candidate_sha
        for directory in (nested, flat):
            directory.mkdir(parents=True, exist_ok=True)
            (directory / "candidate-policy.json").write_bytes(candidate_policy)
            (directory / "policy-delta-authority.json").write_bytes(v1)
            with self.subTest(layout=directory.relative_to(fixture.authority).as_posix()):
                self.assertEqual(admit_paths.provenance_ledger._read_policy_delta_authority(
                    directory / "policy-delta-authority.json", candidate_root=fixture.pr,
                    baseline_policy_bytes=baseline_policy, candidate_policy_bytes=candidate_policy,
                ), verified)


class BatchAdmissionTest(unittest.TestCase):
    def _entries(self, fixture: _Fixture, count: int) -> tuple[list[dict], list[tuple[Path, str, str]]]:
        entries = []
        prs = []
        for index in range(count):
            slug = f"batch-{chr(ord('a') + index)}"
            path = f"docs/{chr(ord('a') + index)}-batch.md"
            root, branch = fixture.new_pr(slug, path, f"# {slug}\n")
            entries.append({
                "pr_worktree": str(root),
                "paths": [path],
                "slug": slug,
                "approval_basis": f"Owner decision for {slug}.",
            })
            prs.append((root, branch, path))
        return entries, prs

    def _assert_every_transition(self, fixture: _Fixture, result: dict) -> None:
        """Every entry's V4 delta approves its own paths on every base the other entries can produce."""
        base_policy = (git(fixture.pr, "show", f"{result['base']}:{admit_paths.POLICY}") + "\n").encode("utf-8")
        path_sets = [set(entry["paths"]) for entry in result["entries"]]
        for mask in range(1 << len(path_sets)):
            selected = [i for i in range(len(path_sets)) if mask & (1 << i)]
            subset_paths = set().union(*(path_sets[i] for i in selected)) if selected else set()
            baseline_policy = base_policy if not selected else admit_paths._candidate_policy(base_policy, subset_paths)[0]
            for candidate_index, paths in enumerate(path_sets):
                if mask & (1 << candidate_index):
                    continue
                candidate_policy = admit_paths._candidate_policy(base_policy, subset_paths | paths)[0]
                record = result["entries"][candidate_index]["policy_delta_record"]
                with self.subTest(subset=selected, candidate=candidate_index):
                    files = {path: (Path(result["entries"][candidate_index]["pr_worktree"]) / path).read_bytes()
                             for path in paths}
                    authority = assert_policy_delta(self, fixture, record, baseline=baseline_policy,
                                                candidate=candidate_policy, files=files)
                    self.assertEqual(authority["include_added"], sorted(paths))
                    self.assertEqual(authority["include_removed"], [])
                    self.assertEqual(authority["exclude_added"], [])
                    self.assertEqual(authority["exclude_removed"], [])
                    self.assertEqual(authority["rule_changes"], [])

    def _assert_one_private_commit(self, fixture: _Fixture, result: dict, before: str) -> None:
        self.assertEqual(result["private_commit"], git(fixture.authority, "rev-parse", "HEAD"))
        self.assertEqual(git(fixture.authority, "rev-parse", f"{result['private_commit']}^"), before)
        committed = sorted(git(fixture.authority, "show", "--name-only", "--format=", "HEAD").splitlines())
        self.assertEqual(committed, result["records"])
        self.assertEqual(git(fixture.authority, "status", "--porcelain", "--", "docs/provenance"), "")
        self.assertFalse(result["pushed"])

    def test_two_pr_batch_covers_every_transition_in_one_private_commit(self) -> None:
        fixture = _Fixture(self)
        batch, prs = self._entries(fixture, 2)
        private_before = git(fixture.authority, "rev-parse", "HEAD")
        result = admit_paths.admit_batch(
            batch=batch, private_repo=fixture.authority, base=fixture.base,
            date="2026-10-22", scratch_root=fixture.tmp,
        )
        self.assertEqual(result["base"], fixture.base)
        self.assertEqual(result["delta_count"], 2)
        self._assert_every_transition(fixture, result)
        self._assert_one_private_commit(fixture, result, private_before)
        self.assertEqual(len({entry["records"][0] for entry in result["entries"]}), 2)
        for entry, (root, _branch, path) in zip(result["entries"], prs, strict=True):
            self.assertEqual(entry["base"], fixture.base)
            self.assertEqual(entry["paths"], [path])
            self.assertEqual(git(root, "merge-base", entry["admit_branch"], fixture.base), fixture.base)

    def test_three_pr_batch_covers_every_transition_in_one_private_commit(self) -> None:
        fixture = _Fixture(self)
        batch, _prs = self._entries(fixture, 3)
        private_before = git(fixture.authority, "rev-parse", "HEAD")
        result = admit_paths.admit_batch(
            batch=batch, private_repo=fixture.authority, base=fixture.base,
            date="2026-10-22", scratch_root=fixture.tmp,
        )
        self.assertEqual(result["delta_count"], 3)
        self._assert_every_transition(fixture, result)
        self._assert_one_private_commit(fixture, result, private_before)

    def test_batch_cli_reads_json(self) -> None:
        fixture = _Fixture(self)
        batch, _prs = self._entries(fixture, 2)
        batch_file = fixture.tmp / "batch.json"
        batch_file.write_text(json.dumps(batch), encoding="utf-8")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = admit_paths.main([
                "--batch", str(batch_file), "--base", fixture.base,
                "--private-repo", str(fixture.authority), "--date", "2026-10-22",
            ])
        self.assertEqual(code, 0)
        self.assertIn("admitted 2 pull requests on shared base", out.getvalue())
        self.assertIn("wrote 2 V4 policy deltas, valid in any landing order", out.getvalue())

    def test_batch_refuses_overlapping_paths_and_has_no_size_cap(self) -> None:
        fixture = _Fixture(self)
        first, _ = fixture.new_pr("overlap-a", "docs/shared.md", "# Shared A\n")
        second, _ = fixture.new_pr("overlap-b", "docs/shared.md", "# Shared B\n")
        overlapping = [
            {"pr_worktree": str(root), "paths": ["docs/shared.md"], "slug": slug,
             "approval_basis": f"Owner decision for {slug}."}
            for root, slug in ((first, "overlap-a"), (second, "overlap-b"))
        ]
        with self.assertRaises(AdmitError) as caught:
            admit_paths._batch_entries(overlapping)
        self.assertEqual(caught.exception.code, "BATCH_PATH_OVERLAP")

        five = [
            {"pr_worktree": str(fixture.pr), "paths": [f"docs/path-{index}.md"], "slug": f"path-{index}",
             "approval_basis": "Owner approved this synthetic path."}
            for index in range(5)
        ]
        self.assertEqual(len(admit_paths._batch_entries(five)), 5)

    def _landing_fixture(self, first: int) -> None:
        fixture = _Fixture(self)
        batch, prs = self._entries(fixture, 2)
        result = admit_paths.admit_batch(
            batch=batch, private_repo=fixture.authority, base=fixture.base,
            date="2026-10-22", scratch_root=fixture.tmp,
        )
        first_root, first_branch, _first_path = prs[first]
        waiting_root, _waiting_branch, waiting_path = prs[1 - first]

        git(first_root, "checkout", "-q", "main")
        git(first_root, "merge", "-q", "--ff-only", first_branch)
        baseline_policy = subprocess.run(
            ["git", "show", f"main:{admit_paths.POLICY}"], cwd=first_root, env={**os.environ, **GIT_ENV},
            check=True, capture_output=True,
        ).stdout
        merge = subprocess.run(
            ["git", "merge", "--no-commit", "--no-ff", "main"], cwd=waiting_root,
            env={**os.environ, **GIT_ENV}, check=False, capture_output=True,
        )
        self.assertIn(merge.returncode, (0, 1), merge.stderr.decode("utf-8", errors="replace"))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = admit_paths.main(["--merge-profile", str(waiting_root)])
        self.assertEqual(code, 0, out.getvalue())
        profile = (waiting_root / admit_paths.POLICY).read_bytes()
        expected_paths = set(prs[first][2:3]) | {waiting_path}
        expected_policy = admit_paths._candidate_policy(
            (git(waiting_root, "show", f"{fixture.base}:{admit_paths.POLICY}") + "\n").encode("utf-8"),
            expected_paths,
        )[0]
        self.assertEqual(profile, expected_policy)
        git(waiting_root, "add", admit_paths.POLICY)
        git(waiting_root, "commit", "-qm", "merge the other admitted path")

        record = result["entries"][1 - first]["policy_delta_record"]
        verified = assert_policy_delta(self, fixture, record, baseline=baseline_policy, candidate=profile,
                                   files={waiting_path: (waiting_root / waiting_path).read_bytes()})
        self.assertEqual(verified["include_added"], [waiting_path])
        self.assertEqual(verified["include_removed"], [])
        self.assertEqual(verified["rule_changes"], [])

    def test_both_two_pr_landing_orders_merge_and_verify_without_a_rekey(self) -> None:
        with self.subTest(order="a then b"):
            self._landing_fixture(0)
        with self.subTest(order="b then a"):
            self._landing_fixture(1)

    def test_merge_profile_refuses_non_path_field_changes(self) -> None:
        fixture = _Fixture(self)
        ours = fixture.pr
        git(ours, "checkout", "-q", "-b", "docs/profile-ours", fixture.base)
        baseline_policy = (git(ours, "show", f"{fixture.base}:{admit_paths.POLICY}") + "\n").encode()
        ours_document = json.loads(baseline_policy)
        ours_document["description"] = "ours changed the policy"
        (ours / admit_paths.POLICY).write_bytes(admit_paths._canonical_profile_bytes(ours_document))
        git(ours, "add", admit_paths.POLICY)
        git(ours, "commit", "-qm", "change a non-path field on ours")

        theirs = fixture.tmp / "profile-theirs"
        git(ours, "worktree", "add", "-q", "-b", "docs/profile-theirs", str(theirs), fixture.base)
        theirs_document = json.loads(baseline_policy)
        theirs_document["description"] = "theirs changed the policy"
        (theirs / admit_paths.POLICY).write_bytes(admit_paths._canonical_profile_bytes(theirs_document))
        git(theirs, "add", admit_paths.POLICY)
        git(theirs, "commit", "-qm", "change a non-path field on theirs")
        merge = subprocess.run(
            ["git", "merge", "--no-commit", "--no-ff", "docs/profile-theirs"], cwd=ours,
            env={**os.environ, **GIT_ENV}, check=False, capture_output=True,
        )
        self.assertEqual(merge.returncode, 1)
        conflicted = (ours / admit_paths.POLICY).read_bytes()
        out = io.StringIO()
        err = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = admit_paths.main(["--merge-profile", str(ours)])
        self.assertEqual(code, 1)
        self.assertIn("MERGE_PROFILE_NON_PATH_FIELD_CHANGED", err.getvalue())
        self.assertEqual((ours / admit_paths.POLICY).read_bytes(), conflicted)


class PolicyDeltaIssueTest(unittest.TestCase):
    """``--policy-delta``: deltas that add no path, including V2 rule changes."""

    BASIS = "Owner decision: synthetic profile cleanup."

    def _commit_profile(self, fixture: _Fixture, change) -> tuple[bytes, bytes]:
        baseline = (fixture.pr / admit_paths.POLICY).read_bytes()
        policy = json.loads(baseline.decode("utf-8"))
        change(policy)
        candidate = admit_paths._canonical_profile_bytes(policy)
        (fixture.pr / admit_paths.POLICY).write_bytes(candidate)
        git(fixture.pr, "add", admit_paths.POLICY)
        git(fixture.pr, "commit", "-qm", "profile change")
        return baseline, candidate

    def _issue(self, fixture: _Fixture, **kwargs) -> dict:
        kwargs.setdefault("approval_basis", self.BASIS)
        returned: dict[str, Any] = admit_paths.issue_policy_delta(pr_worktree=fixture.pr, private_repo=fixture.authority, **kwargs)
        return returned

    def _authority(self, fixture: _Fixture, result: dict) -> tuple[Path, dict]:
        (record,) = result["records"]
        self.assertTrue(record.startswith(f"{admit_paths.POLICY_DELTAS_V4}/"))
        path = fixture.authority / record
        document = json.loads(path.read_text(encoding="utf-8"))
        selector = {**document, "include_added": [item["path"] for item in document["include_added"]]}
        self.assertEqual(path.stem, hashlib.sha256(provenance_ledger.policy_delta_v3_bytes(selector)).hexdigest(),
                         "a V4 delta is named after its selector")
        return path, document

    def test_an_explicit_base_must_be_an_ancestor(self) -> None:
        """A base the branch has not merged would read main's new paths as removed (audit F-af8a5e9b)."""
        fixture = _Fixture(self)
        self._commit_profile(fixture, lambda policy: policy["include_paths"].remove("docs/guide.md"))
        git(fixture.pr, "checkout", "-q", "main")
        fixture.add("docs/other.md", "# Elsewhere\n")
        unrelated = git(fixture.pr, "rev-parse", "HEAD")
        git(fixture.pr, "checkout", "-q", "docs/new-pages-20261022")
        before = git(fixture.authority, "rev-parse", "HEAD")
        with self.assertRaises(AdmitError) as caught:
            self._issue(fixture, base=unrelated)
        self.assertEqual(caught.exception.code, "TRUSTED_BASE_NOT_ANCESTOR")
        self.assertEqual(git(fixture.authority, "rev-parse", "HEAD"), before)
        self.assertEqual(git(fixture.authority, "status", "--porcelain"), "")

    def test_rule_change_issues_a_v4_delta_the_gate_reads(self) -> None:
        fixture = _Fixture(self)

        def change(policy: dict) -> None:
            policy["include_paths"].remove("docs/guide.md")
            policy["build_mode"] = "PUBLIC_SAFE=2"

        baseline, candidate = self._commit_profile(fixture, change)
        result = self._issue(fixture, push=True)

        self.assertEqual(result["schema_version"], 4)
        self.assertEqual(result["base"], fixture.base)
        self.assertEqual(fixture.remote_main(), result["private_commit"])
        path, authority = self._authority(fixture, result)
        self.assertEqual(authority["include_removed"], ["docs/guide.md"])
        self.assertEqual(authority["rule_changes"], [{
            "key": "build_mode",
            "baseline_sha256": hashlib.sha256(b'"PUBLIC_SAFE=1"').hexdigest(),
            "candidate_sha256": hashlib.sha256(b'"PUBLIC_SAFE=2"').hexdigest(),
        }])
        self.assertIn(self.BASIS, git(fixture.authority, "log", "-1", "--format=%B"))
        allowed = assert_policy_delta(self, fixture, path.relative_to(fixture.authority).as_posix(),
                                  baseline=baseline, candidate=candidate, files={})
        self.assertEqual(allowed, provenance_ledger._classify_policy_delta(
            json.loads(baseline), json.loads(candidate)))

    def test_a_removed_rule_entry_binds_the_whole_field(self) -> None:
        fixture = _Fixture(self)

        def seed(policy: dict) -> None:
            policy["exclude_rationale"] = {"docs/private-notes.md": "Private.", "docs/gone.md": "Orphan."}

        self._commit_profile(fixture, seed)
        git(fixture.pr, "update-ref", "refs/remotes/origin/main", "HEAD")
        _, candidate = self._commit_profile(fixture, lambda policy: policy["exclude_rationale"].pop("docs/gone.md"))
        result = self._issue(fixture)

        _, authority = self._authority(fixture, result)
        self.assertEqual(authority["schema_version"], 4)
        self.assertEqual(authority["rule_changes"][0]["candidate_sha256"],
                         hashlib.sha256(json.dumps({"docs/private-notes.md": "Private."}).encode()).hexdigest())
        self.assertFalse(result["pushed"])
        self.assertNotEqual(fixture.remote_main(), result["private_commit"], "nothing is pushed without --push")

    def test_path_only_removal_is_a_v4_delta_with_no_rule_change(self) -> None:
        fixture = _Fixture(self)
        self._commit_profile(fixture, lambda policy: policy["exclude_paths"].remove("docs/private-notes.md"))
        result = self._issue(fixture)
        _, authority = self._authority(fixture, result)
        self.assertEqual(authority["schema_version"], 4)
        self.assertEqual(authority["exclude_removed"], ["docs/private-notes.md"])
        self.assertEqual(authority["rule_changes"], [])

    def test_refusals(self) -> None:
        fixture = _Fixture(self)
        with self.assertRaises(AdmitError) as caught:
            self._issue(fixture)
        self.assertEqual(caught.exception.code, "POLICY_DELTA_EMPTY")
        with self.assertRaises(AdmitError) as caught:
            self._issue(fixture, approval_basis=" ")
        self.assertEqual(caught.exception.code, "APPROVAL_BASIS_REQUIRED")
        fixture.add_pr_path(fixture.pr, "docs/new-page.md", "# New page\n")
        with self.assertRaises(AdmitError) as caught:
            self._issue(fixture)
        self.assertEqual(caught.exception.code, "POLICY_DELTA_ADDS_PATHS")
        self.assertEqual(git(fixture.authority, "status", "--porcelain"), "")

    def test_cli_mode(self) -> None:
        fixture = _Fixture(self)
        self._commit_profile(fixture, lambda policy: policy.update(build_mode="PUBLIC_SAFE=2"))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = admit_paths.main([
                "--policy-delta", str(fixture.pr), "--private-repo", str(fixture.authority),
                "--approval-basis", self.BASIS,
            ])
        self.assertEqual(code, 0)
        self.assertIn("issued a V4 policy delta", out.getvalue())
        self.assertIn("rule_changes: build_mode", out.getvalue())


class ClaimBindingAdmissionTest(unittest.TestCase):
    """V4 admissions bind each new path to its origin claim, and to its bytes only for a byte-identical import."""

    THIRD_PARTY = {"origin_kind": "third_party", "origin": "Synthetic upstream header, byte-identical.",
                   "license": "MIT"}
    RECORD = {"id": "PROV-UPSTREAM", "classification": "upstream-third-party", "evidence_tier": "H",
              "paths": ["src/lib/up.h"], "upstream": "synthetic-upstream",
              "upstream_revision": "commit 0123456789abcdef0123456789abcdef01234567", "upstream_license": "MIT"}

    def _entry(self, fixture: _Fixture, result: AdmissionResult, path: str) -> dict:
        entry: dict = next(
            item for item in fixture.record(result["policy_delta_record"])["include_added"] if item["path"] == path
        )
        return entry

    def _forget_v4(self, fixture: _Fixture, result: AdmissionResult) -> None:
        """Make ``result`` look like an admission recorded before V4 deltas existed."""
        git(fixture.authority, "rm", "-q", result["policy_delta_record"])
        git(fixture.authority, "commit", "-qm", "an admission from before V4 deltas")
        git(fixture.pr, "branch", "-q", "-D", result["admit_branch"])

    def test_bindings_default_by_origin_and_are_recorded_only_when_chosen(self) -> None:
        fixture = _Fixture(self, records=[self.RECORD])
        fixture.add("src/lib/up.h", "int up(void);\n")
        fixture.add("docs/notice.md", "# Notice\n")
        result = fixture.admit("src/lib/up.h", "docs/notice.md", origins={"src/lib/up.h": self.THIRD_PARTY})
        statements = {s["path"]: s for s in fixture.record(result["records"][0])["reviewed_new_paths"]}
        self.assertNotIn("binding", statements["src/lib/up.h"], "the default for a third_party origin")
        self.assertNotIn("binding", statements["docs/notice.md"])
        up, notice = self._entry(fixture, result, "src/lib/up.h"), self._entry(fixture, result, "docs/notice.md")
        self.assertEqual((up["binding"], up["sha256"]), ("bytes", hashlib.sha256(b"int up(void);\n").hexdigest()))
        self.assertEqual(up["claim"], {
            "classification": "upstream_derived", "record_id": "PROV-UPSTREAM",
            "record_classification": "upstream-third-party", "upstream": "synthetic-upstream",
            "upstream_revision": self.RECORD["upstream_revision"], "upstream_license": "MIT",
        })
        self.assertEqual(notice["binding"], "claim")
        self.assertNotIn("sha256", notice)

        # A reviewer's LOCAL DELTA (claim) or a byte-pinned document (bytes) is recorded explicitly.
        git(fixture.pr, "branch", "-q", "-D", result["admit_branch"])
        chosen = fixture.admit(
            "src/lib/up.h", "docs/notice.md", slug="new-pages-v2",
            origins={"src/lib/up.h": {**self.THIRD_PARTY, "binding": "claim"}, "docs/notice.md": {"binding": "bytes"}},
        )
        statements = {s["path"]: s for s in fixture.record(chosen["records"][0])["reviewed_new_paths"]}
        self.assertEqual((statements["src/lib/up.h"]["binding"], statements["docs/notice.md"]["binding"]),
                         ("claim", "bytes"))
        # The same profile change selects the same V4 name; a fresh admission records its new decision there.
        self.assertEqual(chosen["policy_delta_record"], result["policy_delta_record"])
        self.assertEqual(self._entry(fixture, chosen, "src/lib/up.h")["binding"], "claim")
        self.assertEqual(self._entry(fixture, chosen, "docs/notice.md")["binding"], "bytes")
        self.assertIn(chosen["policy_delta_record"],
                      git(fixture.authority, "show", "--name-only", "--format=", chosen["private_commit"]))

        with self.assertRaises(AdmitError) as caught:
            fixture.admit("docs/notice.md", slug="bad", origins={"docs/notice.md": {"binding": "trust-me"}})
        self.assertEqual(caught.exception.code, "ADMISSION_BINDING_INVALID")

    def test_a_binary_or_waived_path_is_bound_to_its_bytes(self) -> None:
        fixture = _Fixture(self)
        shot, png = "docs/new-shot.png", b"\x89PNG\r\n\x1a\n" + bytes(range(32))
        mark, svg = "docs/new-mark.svg", '<svg xmlns="http://www.w3.org/2000/svg"/>\n'
        manifest = {"components": [{"id": mark, "source_path": mark, "disposition": "approved_binary",
                                    "hashes": {"sha256": hashlib.sha256(svg.encode("utf-8")).hexdigest()}}]}
        (fixture.pr / "docs").mkdir(parents=True, exist_ok=True)
        (fixture.pr / shot).write_bytes(png)
        write(fixture.pr, mark, svg)
        write(fixture.pr, "assets/release_manifest.json", json.dumps(manifest) + "\n")
        write(fixture.pr, "docs/new-page.md", "# New page\n")
        git(fixture.pr, "add", "-A")
        git(fixture.pr, "commit", "-qm", "add an image, a waived mark and a page")
        result = fixture.admit(shot, mark, "docs/new-page.md")
        statements = {s["path"]: s for s in fixture.record(result["records"][0])["reviewed_new_paths"]}
        self.assertEqual((statements[shot].get("binding"), statements[mark].get("binding")), ("bytes", "bytes"))
        self.assertNotIn("binding", statements["docs/new-page.md"])
        self.assertEqual(self._entry(fixture, result, shot)["sha256"], hashlib.sha256(png).hexdigest())
        self.assertEqual(self._entry(fixture, result, "docs/new-page.md")["binding"], "claim")
        # A claim binding chosen for such a path is refused.
        git(fixture.pr, "branch", "-q", "-D", result["admit_branch"])
        for path in (shot, mark):
            with self.subTest(path):
                with self.assertRaises(AdmitError) as caught:
                    fixture.admit(path, slug="claim", origins={path: {"binding": "claim"}})
                self.assertEqual(caught.exception.code, "ADMISSION_BINDING_BYTES_REQUIRED")

    def test_cli_binding_flag(self) -> None:
        fixture = _Fixture(self)
        fixture.add("docs/new-page.md", "# New page\n")
        out = io.StringIO()
        with mock.patch.object(admit_paths.tempfile, "tempdir", str(fixture.tmp)), contextlib.redirect_stdout(out):
            code = admit_paths.main([
                str(fixture.pr), "docs/new-page.md", "--approval-basis", "Owner request.", "--binding", "bytes",
                "--private-repo", str(fixture.authority), "--date", "2026-10-22",
            ])
        self.assertEqual(code, 0)
        self.assertIn("docs/new-page.md: reviewed_documentation (bound to its bytes)", out.getvalue())
        self.assertIn("V4 policy delta docs/provenance/policy-deltas-v4/", out.getvalue())

    def test_rekey_of_an_edited_claim_bound_path_reuses_its_admission(self) -> None:
        """Tonight's case: admitted, then a hook trimmed a blank line. One re-key, no new decision."""
        fixture = _Fixture(self)
        fixture.add("docs/b.md", "# B\n\n\n")
        first = fixture.admit("docs/b.md")
        recorded = (fixture.authority / first["records"][0]).read_bytes()
        self._forget_v4(fixture, first)
        fixture.add("docs/b.md", "# B\n")

        rekeyed = fixture.admit("docs/b.md", rekey=True, approval_basis=None)
        self.assertEqual(rekeyed["records"][0], first["records"][0])
        self.assertEqual((fixture.authority / first["records"][0]).read_bytes(), recorded, "no new decision")
        self.assertEqual(self._entry(fixture, rekeyed, "docs/b.md")["binding"], "claim")

    def test_rekey_of_an_edited_byte_bound_path_is_refused(self) -> None:
        fixture = _Fixture(self, records=[self.RECORD])
        fixture.add("src/lib/up.h", "int up(void);\n")
        first = fixture.admit("src/lib/up.h", origins={"src/lib/up.h": self.THIRD_PARTY})
        self._forget_v4(fixture, first)
        fixture.add("src/lib/up.h", "int up(void);\n\n")
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("src/lib/up.h", rekey=True, approval_basis=None)
        self.assertEqual(caught.exception.code, "REKEY_ADMISSION_MISSING")

    def test_rekey_refuses_admissions_that_record_different_decisions(self) -> None:
        fixture = _Fixture(self)
        fixture.add("docs/b.md", "# B\n")
        first = fixture.admit("docs/b.md")
        git(fixture.pr, "branch", "-q", "-D", first["admit_branch"])
        second = fixture.admit("docs/b.md", slug="new-pages-v2", origins={"docs/b.md": {"binding": "bytes"}})
        self._forget_v4(fixture, second)
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("docs/b.md", rekey=True, approval_basis=None)
        self.assertEqual(caught.exception.code, "REKEY_ADMISSION_AMBIGUOUS")


class ComposeV4Test(unittest.TestCase):
    """``--compose-v4``: one landing batch carries several admitted profile changes under one V4 name."""

    RECORD = ClaimBindingAdmissionTest.RECORD
    THIRD_PARTY = ClaimBindingAdmissionTest.THIRD_PARTY

    def setUp(self) -> None:
        self._worktrees = 0

    @staticmethod
    def _baseline(fixture: _Fixture) -> bytes:
        return git_bytes(fixture.pr, "show", f"{fixture.base}:{admit_paths.POLICY}")

    def _component(self, fixture: _Fixture, change, added: dict[str, tuple[str, str]] | None = None,
                   *, baseline: bytes | None = None) -> str:
        """Commit the V4 delta of ``change`` on the base profile, as an admission writes it; return its name.

        ``added`` maps each added path to ``(content, binding)``.
        """
        baseline = baseline or self._baseline(fixture)
        document = json.loads(baseline.decode("utf-8"))
        change(document)
        candidate = admit_paths._canonical_profile_bytes(document)
        claims = authority_claims(fixture)
        record, authority, _delta = admit_paths.policy_delta_authority(baseline, candidate, {
            path: {"sha256": hashlib.sha256(content.encode()).hexdigest(), "binding": binding, "claim": claims(path)}
            for path, (content, binding) in (added or {}).items()
        })
        target = fixture.authority / record
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(authority)
        git(fixture.authority, "add", record)
        git(fixture.authority, "commit", "-qm", f"component {Path(record).stem[:8]}")
        return Path(record).stem

    def _candidate(self, fixture: _Fixture, changes: list, files: dict[str, str]) -> tuple[Path, bytes]:
        """A batch worktree on the base whose HEAD carries ``files`` and every profile change."""
        self._worktrees += 1
        worktree = fixture.worktree(f"compose-batch-{self._worktrees}")
        for path, content in files.items():
            write(worktree, path, content)
        document = json.loads(self._baseline(fixture).decode("utf-8"))
        for change in changes:
            change(document)
        profile = admit_paths._canonical_profile_bytes(document)
        (worktree / admit_paths.POLICY).write_bytes(profile)
        git(worktree, "add", "-A")
        git(worktree, "commit", "-qm", "synthetic landing batch")
        return worktree, profile

    @staticmethod
    def _adds(*paths: str):
        def change(document: dict) -> None:
            document["include_paths"] = sorted(set(document["include_paths"]) | set(paths))
        return change

    def _compose(self, fixture: _Fixture, worktree: Path, keys: list[str], **kwargs) -> dict:
        returned: dict[str, Any] = admit_paths.compose_policy_delta_v4(
            worktree=worktree, base=fixture.base, components=keys, private_repo=fixture.authority, **kwargs)
        return returned

    def _assert_derived(self, fixture: _Fixture, result: dict, *, candidate: bytes, files: dict[str, bytes],
                        bindings: dict[str, str]) -> None:
        """The composed delta is the derivation, byte for byte, under the batch's name, and the verifier passes it."""
        baseline = self._baseline(fixture)
        baseline_document = json.loads(baseline.decode("utf-8"))
        candidate_document = json.loads(candidate.decode("utf-8"))
        record = f"{admit_paths.POLICY_DELTAS_V4}/{result['key']}.json"
        self.assertEqual(result["records"], [record])
        self.assertEqual(result["key"], provenance_ledger.policy_delta_v4_key(baseline_document, candidate_document))
        derived = provenance_ledger.derive_policy_delta_v4(
            baseline_document, candidate_document,
            digest_of=lambda path: hashlib.sha256(files[path]).hexdigest() if path in files else None,
            claim_of=authority_claims(fixture), binding_of=bindings.__getitem__,
        )
        self.assertEqual((fixture.authority / record).read_bytes(), provenance_ledger.policy_delta_v3_bytes(derived))
        verified = assert_policy_delta(self, fixture, record, baseline=baseline, candidate=candidate, files=files)
        self.assertEqual(verified, provenance_ledger._classify_policy_delta(baseline_document, candidate_document))
        # One private commit holding only the composed delta, naming every component; nothing pushed.
        self.assertEqual(git(fixture.authority, "show", "--name-only", "--format=", "HEAD").splitlines(), [record])
        message = git(fixture.authority, "log", "-1", "--format=%B")
        for key in result["components"]:
            self.assertIn(key, message)
        self.assertIn("no new decision", message)
        self.assertEqual(git(fixture.authority, "status", "--porcelain"), "")
        self.assertFalse(result["pushed"])

    def test_a_batch_with_a_rule_test_composes_what_the_rule_leaves(self) -> None:
        """The attestation takes the test out first, so the composed delta is filed under the residual name.

        Failing-before: the test was in no component, so composing refused it as uncovered."""
        fixture = _Fixture(self)
        docs = ["docs/compose-a.md", "docs/compose-b.md"]
        test = "tools/test_compose_rule.py"
        keys = [self._component(fixture, self._adds(path), {path: (f"# {path}\n", "claim")}) for path in docs]
        files = {**{path: f"# {path}\n" for path in docs}, test: test_provenance_ledger.RULE_GOOD_PY.decode()}
        worktree, _candidate = self._candidate(fixture, [self._adds(*docs, test)], files)
        result = self._compose(fixture, worktree, keys)
        self.assertEqual(result["delta"]["include_added"], docs)
        head = git(worktree, "rev-parse", "HEAD")
        self.assertEqual(result["key"], verifier.policy_delta_key_v4_residual(
            repo=worktree, base_rev=fixture.base, candidate_rev=head))
        # A batch whose only profile change is the rule's needs no composed delta.
        only, _ = self._candidate(fixture, [self._adds(test)], {test: files[test]})
        with self.assertRaises(AdmitError) as caught:
            self._compose(fixture, only, keys)
        self.assertEqual(caught.exception.code, "COMPOSE_V4_NOT_NEEDED")

    def test_two_admitted_pull_requests_compose_into_the_batch_delta(self) -> None:
        fixture = _Fixture(self)
        paths = ["docs/compose-a.md", "docs/compose-b.md"]
        entries = []
        for path in paths:
            slug = Path(path).stem
            pr = fixture.worktree(slug)
            fixture.add_pr_path(pr, path, f"# {slug}\n")
            entries.append({"pr_worktree": str(pr), "paths": [path], "slug": slug,
                            "approval_basis": f"Owner decision: {slug}."})
        batch = admit_paths.admit_batch(batch=entries, private_repo=fixture.authority, base=fixture.base,
                                        date="2026-10-22", scratch_root=fixture.tmp)
        keys = [Path(delta["record"]).stem for delta in batch["deltas"]]
        admissions = {path: (fixture.authority / path).read_bytes() for path in batch["records"]}
        remote_before = fixture.remote_main()

        files = {path: f"# {Path(path).stem}\n" for path in paths}
        worktree, candidate = self._candidate(fixture, [self._adds(*paths)], files)
        # Without the union, the batch's name selects no delta: the gap this mode fills.
        self.assertNotIn(provenance_ledger.policy_delta_v4_key(
            json.loads(self._baseline(fixture)), json.loads(candidate)), keys)
        result = self._compose(fixture, worktree, keys)

        self._assert_derived(fixture, result, candidate=candidate,
                             files={path: content.encode() for path, content in files.items()},
                             bindings=dict.fromkeys(paths, "claim"))
        self.assertEqual(result["delta"]["include_added"], paths)
        self.assertEqual(fixture.remote_main(), remote_before)
        for path, raw in admissions.items():
            self.assertEqual((fixture.authority / path).read_bytes(), raw, "the components are left as recorded")

        # Composing again records nothing new; --push publishes private main.
        again = self._compose(fixture, worktree, keys, push=True)
        self.assertEqual(again["private_commit"], result["private_commit"])
        self.assertEqual(fixture.remote_main(), result["private_commit"])

    def test_three_components_with_removals_exclusions_rules_and_a_byte_bound_import(self) -> None:
        fixture = _Fixture(self, records=[self.RECORD])

        def removes_guide(document: dict) -> None:
            document["include_paths"].remove("docs/guide.md")

        def rule_and_exclusion(document: dict) -> None:
            document["build_mode"] = "PUBLIC_SAFE=2"
            document["exclude_paths"].remove("docs/private-notes.md")

        added = {"src/lib/up.h": ("int up(void);\n", "bytes"), "docs/notice.md": ("# Notice\n", "claim")}
        keys = [
            self._component(fixture, self._adds(*added), added),
            self._component(fixture, removes_guide),
            self._component(fixture, rule_and_exclusion),
        ]
        worktree, candidate = self._candidate(
            fixture, [self._adds(*added), removes_guide, rule_and_exclusion],
            {path: content for path, (content, _binding) in added.items()})
        result = self._compose(fixture, worktree, keys, assisted_by="Test Tool (test-model)")

        self._assert_derived(fixture, result, candidate=candidate,
                             files={path: content.encode() for path, (content, _binding) in added.items()},
                             bindings={path: binding for path, (_content, binding) in added.items()})
        self.assertEqual(result["delta"], {
            "include_added": ["docs/notice.md", "src/lib/up.h"], "include_removed": ["docs/guide.md"],
            "exclude_added": [], "exclude_removed": ["docs/private-notes.md"], "rule_changes": ["build_mode"],
        })
        self.assertIn("Assisted-by: Test Tool (test-model)", git(fixture.authority, "log", "-1", "--format=%B"))

    def _assert_refused(self, fixture: _Fixture, code: str, worktree: Path, keys: list[str]) -> None:
        before = git(fixture.authority, "rev-parse", "HEAD")
        with self.assertRaises(AdmitError) as caught:
            self._compose(fixture, worktree, keys)
        self.assertEqual(caught.exception.code, code, str(caught.exception))
        self.assertEqual(git(fixture.authority, "rev-parse", "HEAD"), before)
        self.assertEqual(git(fixture.authority, "status", "--porcelain"), "")

    def test_refusals(self) -> None:
        fixture = _Fixture(self, records=[self.RECORD])
        doc = {path: (f"# {Path(path).stem}\n", "claim") for path in
               ("docs/a.md", "docs/b.md", "docs/c.md", "docs/shared.md")}

        def pick(*paths: str) -> dict:
            return {path: doc[path] for path in paths}

        a = self._component(fixture, self._adds("docs/a.md"), pick("docs/a.md"))
        b = self._component(fixture, self._adds("docs/b.md"), pick("docs/b.md"))
        both, _ = self._candidate(fixture, [self._adds("docs/a.md", "docs/b.md")],
                                  {"docs/a.md": doc["docs/a.md"][0], "docs/b.md": doc["docs/b.md"][0]})

        with self.subTest("one component"):
            self._assert_refused(fixture, "COMPOSE_V4_COMPONENTS_INVALID", both, [a])
        with self.subTest("a component twice"):
            self._assert_refused(fixture, "COMPOSE_V4_COMPONENTS_INVALID", both, [a, a])
        with self.subTest("unknown component"):
            self._assert_refused(fixture, "COMPOSE_V4_COMPONENT_MISSING", both, [a, "0" * 64])
        with self.subTest("a component filed under another name"):
            alias = hashlib.sha256(b"alias").hexdigest()
            target = fixture.authority / admit_paths.POLICY_DELTAS_V4 / f"{alias}.json"
            target.write_bytes((fixture.authority / admit_paths.POLICY_DELTAS_V4 / f"{b}.json").read_bytes())
            git(fixture.authority, "add", "-A")
            git(fixture.authority, "commit", "-qm", "misfiled delta")
            self._assert_refused(fixture, "COMPOSE_V4_COMPONENT_KEY_MISMATCH", both, [a, alias])

        with self.subTest("overlapping include_added"):
            shared_a = self._component(fixture, self._adds("docs/a.md", "docs/shared.md"),
                                       pick("docs/a.md", "docs/shared.md"))
            shared_b = self._component(fixture, self._adds("docs/b.md", "docs/shared.md"),
                                       pick("docs/b.md", "docs/shared.md"))
            worktree, _ = self._candidate(
                fixture, [self._adds("docs/a.md", "docs/b.md", "docs/shared.md")],
                {path: doc[path][0] for path in ("docs/a.md", "docs/b.md", "docs/shared.md")})
            self._assert_refused(fixture, "COMPOSE_V4_PATH_OVERLAP", worktree, [shared_a, shared_b])

        def removes(*paths: str):
            def change(document: dict) -> None:
                document["include_paths"] = sorted(set(document["include_paths"]) - set(paths))
            return change

        with self.subTest("overlapping include_removed"):
            first = self._component(fixture, removes("docs/guide.md"))
            second = self._component(fixture, removes("docs/guide.md", "README.md"))
            worktree, _ = self._candidate(fixture, [removes("docs/guide.md", "README.md")], {})
            self._assert_refused(fixture, "COMPOSE_V4_PATH_OVERLAP", worktree, [first, second])

        def unexcludes(document: dict) -> None:
            document["exclude_paths"].remove("docs/private-notes.md")

        def excludes(path: str):
            def change(document: dict) -> None:
                document["exclude_paths"] = sorted(set(document["exclude_paths"]) | {path})
            return change

        with self.subTest("overlapping exclude entries"):
            first = self._component(fixture, unexcludes)
            def unexclude_and_exclude(document: dict) -> None:
                unexcludes(document)
                excludes("docs/x.md")(document)

            second = self._component(fixture, unexclude_and_exclude)
            worktree, _ = self._candidate(fixture, [unexcludes, excludes("docs/x.md")], {})
            self._assert_refused(fixture, "COMPOSE_V4_EXCLUDE_OVERLAP", worktree, [first, second])

        def build_mode(document: dict) -> None:
            document["build_mode"] = "PUBLIC_SAFE=2"

        def description(document: dict) -> None:
            document["description"] = "synthetic"

        with self.subTest("rule changes in two components"):
            first = self._component(fixture, build_mode)
            second = self._component(fixture, description)
            worktree, _ = self._candidate(fixture, [build_mode, description], {})
            self._assert_refused(fixture, "COMPOSE_V4_RULE_CHANGES_SHARED", worktree, [first, second])

        with self.subTest("a rule admitted against another base value"):
            other_base = json.loads(self._baseline(fixture))
            other_base["build_mode"] = "PUBLIC_SAFE=0"
            stale = self._component(fixture, build_mode,
                                    baseline=admit_paths._canonical_profile_bytes(other_base))
            worktree, _ = self._candidate(fixture, [self._adds("docs/a.md"), build_mode],
                                          {"docs/a.md": doc["docs/a.md"][0]})
            self._assert_refused(fixture, "COMPOSE_V4_UNION_MISMATCH", worktree, [a, stale])

        with self.subTest("a path no component covers"):
            worktree, _ = self._candidate(fixture, [self._adds("docs/a.md", "docs/b.md", "docs/c.md")],
                                          {path: doc[path][0] for path in ("docs/a.md", "docs/b.md", "docs/c.md")})
            self._assert_refused(fixture, "COMPOSE_V4_PATH_UNCOVERED", worktree, [a, b])

        with self.subTest("a component change the batch does not make"):
            worktree, _ = self._candidate(fixture, [self._adds("docs/a.md")], {"docs/a.md": doc["docs/a.md"][0]})
            self._assert_refused(fixture, "COMPOSE_V4_COMPONENT_NOT_IN_CANDIDATE", worktree, [a, b])

        upstream = {"src/lib/up.h": ("int up(void);\n", "bytes")}
        up = self._component(fixture, self._adds("src/lib/up.h"), upstream)
        with self.subTest("an edited byte-bound import"):
            worktree, _ = self._candidate(fixture, [self._adds("src/lib/up.h", "docs/a.md")],
                                          {"src/lib/up.h": "int up(void);\n\n", "docs/a.md": doc["docs/a.md"][0]})
            self._assert_refused(fixture, "COMPOSE_V4_BYTES_MISMATCH", worktree, [up, a])

        with self.subTest("a trusted claim changed since its admission"):
            worktree, _ = self._candidate(fixture, [self._adds("src/lib/up.h", "docs/a.md")],
                                          {"src/lib/up.h": upstream["src/lib/up.h"][0],
                                           "docs/a.md": doc["docs/a.md"][0]})
            ledger_path = fixture.authority / admit_paths.TRUSTED_LEDGER
            ledger = json.loads(ledger_path.read_text(encoding="utf-8"))
            for record in ledger["records"]:
                if record["id"] == self.RECORD["id"]:
                    record["upstream_revision"] = "commit " + "f" * 40
            write(fixture.authority, admit_paths.TRUSTED_LEDGER, json.dumps(ledger, indent=2) + "\n")
            git(fixture.authority, "commit", "-qam", "the upstream record now names another revision")
            self._assert_refused(fixture, "COMPOSE_V4_CLAIM_MISMATCH", worktree, [up, a])

    def test_more_refusals(self) -> None:
        fixture = _Fixture(self, records=[self.RECORD])
        a = self._component(fixture, self._adds("docs/a.md"), {"docs/a.md": ("# a\n", "claim")})
        b = self._component(fixture, self._adds("docs/b.md"), {"docs/b.md": ("# b\n", "claim")})
        both, candidate = self._candidate(fixture, [self._adds("docs/a.md", "docs/b.md")],
                                          {"docs/a.md": "# a\n", "docs/b.md": "# b\n"})
        v4_dir = fixture.authority / admit_paths.POLICY_DELTAS_V4

        def commit_misfiled(name: str, raw: bytes) -> str:
            key = hashlib.sha256(name.encode()).hexdigest()
            (v4_dir / f"{key}.json").write_bytes(raw)
            git(fixture.authority, "add", "-A")
            git(fixture.authority, "commit", "-qm", f"misfiled {name}")
            return key

        with self.subTest("a component that does not parse"):
            junk = commit_misfiled("junk", b"not a json document\n")
            self._assert_refused(fixture, "COMPOSE_V4_COMPONENT_INVALID", both, [a, junk])
        with self.subTest("a component that parses but is not canonical"):
            raw = (v4_dir / f"{b}.json").read_bytes()
            loose = commit_misfiled("loose", json.dumps(json.loads(raw), indent=4).encode() + b"\n")
            self._assert_refused(fixture, "COMPOSE_V4_COMPONENT_INVALID", both, [a, loose])
        for name in ("not hex", "A" * 64, "a" * 63):
            with self.subTest(f"a name that is not 64 lowercase hex: {name!r}"):
                self._assert_refused(fixture, "COMPOSE_V4_COMPONENTS_INVALID", both, [a, name])

        with self.subTest("one path in different lists of two components"):
            adds_x = self._component(fixture, self._adds("docs/x.md"), {"docs/x.md": ("# x\n", "claim")})
            excludes_x = self._component(
                fixture, lambda document: document.__setitem__(
                    "exclude_paths", sorted({*document["exclude_paths"], "docs/x.md"})))
            worktree, _ = self._candidate(
                fixture, [self._adds("docs/x.md"), lambda document: document.__setitem__(
                    "exclude_paths", sorted({*document["exclude_paths"], "docs/x.md"}))], {"docs/x.md": "# x\n"})
            self._assert_refused(fixture, "COMPOSE_V4_PATH_OVERLAP", worktree, [adds_x, excludes_x])

        with self.subTest("a base that is not an ancestor of the batch"):
            elsewhere = git(fixture.pr, "commit-tree", f"{fixture.base}^{{tree}}", "-p", fixture.base,
                            "-m", "another line of history")
            before = git(fixture.authority, "rev-parse", "HEAD")
            with self.assertRaises(AdmitError) as caught:
                admit_paths.compose_policy_delta_v4(worktree=both, base=elsewhere, components=[a, b],
                                                    private_repo=fixture.authority)
            self.assertEqual(caught.exception.code, "TRUSTED_BASE_NOT_ANCESTOR")
            self.assertEqual(git(fixture.authority, "rev-parse", "HEAD"), before)

        with self.subTest("a batch profile that is not canonical"):
            worktree = fixture.worktree("compose-loose-profile")
            write(worktree, "docs/a.md", "# a\n")
            write(worktree, "docs/b.md", "# b\n")
            document = json.loads(candidate.decode("utf-8"))
            (worktree / admit_paths.POLICY).write_text(json.dumps(document, indent=4) + "\n", encoding="utf-8")
            git(worktree, "add", "-A")
            git(worktree, "commit", "-qm", "a profile in another format")
            self._assert_refused(fixture, "POLICY_PROFILE_NOT_CANONICAL", worktree, [a, b])

        with self.subTest("an authority checkout with an uncommitted record"):
            stray = fixture.authority / "docs/provenance/uncommitted.json"
            stray.write_text("{}\n", encoding="utf-8")
            before = git(fixture.authority, "rev-parse", "HEAD")
            with self.assertRaises(AdmitError) as caught:
                self._compose(fixture, both, [a, b])
            self.assertEqual(caught.exception.code, "AUTHORITY_DIRTY")
            self.assertEqual(git(fixture.authority, "rev-parse", "HEAD"), before)
            self.assertTrue(stray.is_file(), "the stray file is left as it was")
            stray.unlink()
            self.assertEqual(git(fixture.authority, "status", "--porcelain"), "")

    def test_cli_mode(self) -> None:
        fixture = _Fixture(self)
        files = {"docs/a.md": "# a\n", "docs/b.md": "# b\n"}
        keys = [self._component(fixture, self._adds(path), {path: (content, "claim")})
                for path, content in files.items()]
        worktree, _ = self._candidate(fixture, [self._adds(*files)], files)
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            refused = admit_paths.main(["--compose-v4", str(worktree), "--components", *keys,
                                        "--private-repo", str(fixture.authority)])
            self.assertEqual(refused, 1)
            self.assertIn("--compose-v4 needs --base and --components", err.getvalue())
            refused = admit_paths.main(["--compose-v4", str(worktree), "--base", fixture.base, "--components",
                                        *keys, "--approval-basis", "a new decision",
                                        "--private-repo", str(fixture.authority)])
            self.assertEqual(refused, 1)
            code = admit_paths.main(["--compose-v4", str(worktree), "--base", fixture.base, "--components", *keys,
                                     "--private-repo", str(fixture.authority)])
        self.assertEqual(code, 0, err.getvalue())
        self.assertIn("composed V4 policy delta", out.getvalue())
        self.assertIn("include_added: docs/a.md, docs/b.md", out.getvalue())
        self.assertIn("Left to do:", out.getvalue())


class HookCheckTest(unittest.TestCase):
    """Before reading or pinning a byte, admit_paths applies the byte-rewriting hooks' rules.

    The rules run in pure Python on the blobs at the pull request head, with the trusted base's
    exclusions. Nothing from the pull request is executed (#1889 security review).
    """

    def setUp(self) -> None:
        self.enterContext(mock.patch.object(admit_paths, "check_rewriting_hooks", _REAL_HOOK_CHECK))
        self.tmp = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="nakagawa-admit-hooks-test-")))

    def _repo(
        self, base_files: dict[str, bytes], head_files: dict[str, bytes], name: str = "repo",
        unfiltered_head: bool = False,
    ) -> tuple[Path, str, str]:
        """``unfiltered_head`` commits the head files' exact bytes, past the base's ``.gitattributes``."""
        repo = self.tmp / name
        repo.mkdir()
        git(repo, "init", "-q")
        git(repo, "config", "core.autocrlf", "false")
        for files in (base_files, head_files):
            for relative, data in files.items():
                path = repo / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(data)
            (repo / "anchor").write_bytes(str(len(files)).encode() + b"\n")
            git(repo, "add", "-A")
            if unfiltered_head and files is head_files:
                for relative in files:
                    blob = git(repo, "hash-object", "-w", "--no-filters", "--", relative)
                    git(repo, "update-index", "--cacheinfo", f"100644,{blob},{relative}")
            git(repo, "commit", "-qm", "commit")
            if files is base_files:
                base = git(repo, "rev-parse", "HEAD")
        return repo, base, git(repo, "rev-parse", "HEAD")

    def test_refuses_when_the_hooks_would_rewrite_and_admits_after_the_fix_is_committed(self) -> None:
        fixture = _Fixture(self)
        fixture.add("docs/new-page.md", "# New page  \n\n\n")
        private_before = git(fixture.authority, "rev-parse", "HEAD")
        with self.assertRaises(AdmitError) as caught:
            fixture.admit("docs/new-page.md")
        self.assertEqual(caught.exception.code, "ADMIT_HOOKS_WOULD_REWRITE")
        self.assertIn("docs/new-page.md: trailing whitespace on line 1 (trailing-whitespace)", str(caught.exception))
        self.assertIn("more than one line ending", str(caught.exception))
        self.assertEqual(git(fixture.authority, "rev-parse", "HEAD"), private_before, "nothing recorded")
        self.assertEqual(git(fixture.pr, "branch", "--list", "admit/*"), "", "no admission branch")
        self.assertEqual(git(fixture.pr, "status", "--porcelain"), "", "the pull request worktree is untouched")

        digest = fixture.add("docs/new-page.md", "# New page\n")
        result = fixture.admit("docs/new-page.md")
        (statement,) = fixture.record(result["records"][0])["reviewed_new_paths"]
        self.assertEqual(statement["sha256"], digest)

    def test_each_rule_matches_the_hook_it_stands_for(self) -> None:
        # identify gives a name without an extension no tag, so its content test decides.
        self.enterContext(mock.patch.object(admit_paths, "_identify_filename_tags", return_value=set()))

        def findings(data: bytes) -> dict[str, str]:
            found: dict[str, str] = admit_paths.rewriting_hook_findings(data, "notes")
            return found

        self.assertEqual(findings(b""), {})
        self.assertEqual(findings(b"clean\ntext\n"), {})
        self.assertEqual(set(findings(b"a \nb\n")), {"trailing-whitespace"})
        self.assertEqual(set(findings(b"a\nb\t")), {"trailing-whitespace", "end-of-file-fixer"})
        self.assertEqual(set(findings(b"a\nb")), {"end-of-file-fixer"})
        self.assertEqual(set(findings(b"a\n\n")), {"end-of-file-fixer"})
        self.assertEqual(set(findings(b"\n")), {"end-of-file-fixer"})
        self.assertEqual(set(findings(b"a\r\nb\r\n")), {"mixed-line-ending"})
        self.assertEqual(set(findings(b"a\rb\n")), {"mixed-line-ending"})
        self.assertEqual(set(findings(b"\xef\xbb\xbfa\n")), {"fix-byte-order-marker"})
        self.assertEqual(findings(b"\x00\x01binary \r\n\n\n"), {}, "binary files are left alone, as identify types them")

    @unittest.skipUnless(admit_paths._identify_filename_tags("x.txt") is not None, "identify is not installed")
    def test_the_file_name_types_a_file_before_its_content_as_identify_does(self) -> None:
        """A ``.txt`` file with a NUL is text to pre-commit, so the text hooks rewrite it (audit F-1dbfd4f7)."""
        findings = admit_paths.rewriting_hook_findings
        self.assertEqual(set(findings(b"\x00 data \nno end", "tests/fixtures/sample.txt")),
                         {"trailing-whitespace", "end-of-file-fixer"})
        self.assertEqual(findings(b"text only \n", "assets/logo.png"), {}, "a .png is binary by name")
        self.assertEqual(findings(b"\x00 data \n", "assets/table.bin2"), {}, "no tag from the name: content decides")
        repo, base, head = self._repo({"README": b"base\n"}, {"tests/fixtures/sample.txt": b"\x00head \n"})
        with self.assertRaises(AdmitError) as caught:
            admit_paths.check_rewriting_hooks(repo, base, head, ["tests/fixtures/sample.txt"])
        self.assertEqual(caught.exception.code, "ADMIT_HOOKS_WOULD_REWRITE")
        self.assertIn("tests/fixtures/sample.txt: trailing whitespace on line 1", str(caught.exception))

    def test_without_identify_a_binary_looking_file_is_refused_by_name(self) -> None:
        self.enterContext(mock.patch.object(admit_paths, "_identify_filename_tags", return_value=None))
        with self.assertRaises(AdmitError) as caught:
            admit_paths.rewriting_hook_findings(b"\x00 data \n", "tests/fixtures/sample.txt")
        self.assertEqual(caught.exception.code, "ADMIT_HOOKS_TYPING_UNAVAILABLE")
        self.assertIn("tests/fixtures/sample.txt", str(caught.exception))
        self.assertEqual(set(admit_paths.rewriting_hook_findings(b"text \n", "assets/logo.png")),
                         {"trailing-whitespace"}, "a text-looking file is checked as text")

    def test_hooks_the_trusted_base_does_not_declare_are_not_applied(self) -> None:
        """No configured hook removes a byte-order mark; CRLF in a text path stays refused (audit F-f76b74f6)."""
        declared = (
            b"repos:\n  - repo: https://github.com/pre-commit/pre-commit-hooks\n    rev: v6.0.0\n    hooks:\n"
            b"      - id: trailing-whitespace\n      - id: end-of-file-fixer\n"
        )
        head_files = {"docs/bom.md": b"\xef\xbb\xbf# Imported\n", "docs/crlf.md": b"a\r\nb\r\n"}
        repo, base, head = self._repo({admit_paths.PRE_COMMIT_CONFIG: declared}, head_files)
        admit_paths.check_rewriting_hooks(repo, base, head, ["docs/bom.md"])
        with self.assertRaises(AdmitError) as caught:
            admit_paths.check_rewriting_hooks(repo, base, head, ["docs/crlf.md"])
        self.assertIn("docs/crlf.md: CRLF", str(caught.exception))
        self.assertIn("(Git text normalization; convert it to LF)", str(caught.exception),
                      "no configured hook is named for a rewrite no hook makes (audit F-b51af626)")

        self.tmp = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="nakagawa-admit-hooks-test-")))
        bom_declared = declared + b"      - id: fix-byte-order-marker\n"
        repo, base, head = self._repo({admit_paths.PRE_COMMIT_CONFIG: bom_declared}, head_files)
        with self.assertRaises(AdmitError) as caught:
            admit_paths.check_rewriting_hooks(repo, base, head, ["docs/bom.md"])
        self.assertIn("docs/bom.md: a UTF-8 byte-order mark (fix-byte-order-marker)", str(caught.exception))

    def test_exclusions_come_from_the_trusted_base_not_the_pull_request(self) -> None:
        base_config = (
            b"exclude: |\n  (?x)^(\n      third_party/|\n      build/\n  )\n"
            b"repos:\n  - repo: https://github.com/pre-commit/pre-commit-hooks\n    rev: v6.0.0\n    hooks:\n"
            b"      - id: trailing-whitespace\n        # a comment\n        exclude: ^docs/legacy\\.md$\n"
            b"      - id: end-of-file-fixer\n        exclude: >-\n          ^docs/table\\.dat$\n"
            b"      - id: check-json\n        exclude: ^docs/legacy2\\.md$\n"
        )
        repo, base, head = self._repo(
            {admit_paths.PRE_COMMIT_CONFIG: base_config},
            {
                # The candidate widens every exclusion; it must have no effect.
                admit_paths.PRE_COMMIT_CONFIG: b"exclude: .*\n",
                "docs/legacy.md": b"kept as recorded \n",
                "docs/legacy2.md": b"not excluded for this hook \n",
                "docs/table.dat": b"no final newline",
                "third_party/lib/x.c": b"int x; \r\n\r\n",
                "docs/clean.md": b"# Clean\n",
            },
        )
        check = admit_paths.check_rewriting_hooks
        self.assertEqual(
            check(repo, base, head, ["docs/legacy.md", "docs/table.dat", "third_party/lib/x.c", "docs/clean.md"]),
            list(admit_paths.REWRITING_HOOKS),
        )
        with self.assertRaises(AdmitError) as caught:
            check(repo, base, head, ["docs/legacy2.md", "docs/clean.md"])
        self.assertEqual(caught.exception.code, "ADMIT_HOOKS_WOULD_REWRITE")
        self.assertIn("docs/legacy2.md", str(caught.exception))
        self.assertNotIn("docs/clean.md:", str(caught.exception))

    def test_line_endings_follow_the_base_gitattributes(self) -> None:
        repo, base, head = self._repo(
            {".gitattributes": b"* text=auto eol=lf\n*.dat -text\n"},
            {".gitattributes": b"* -text\n", "assets/table.dat": b"a\r\nb\r\n", "docs/page.md": b"a\r\nb\r\n"},
        )
        admit_paths.check_rewriting_hooks(repo, base, head, ["assets/table.dat"])
        with self.assertRaises(AdmitError) as caught:
            admit_paths.check_rewriting_hooks(repo, base, head, ["docs/page.md"])
        self.assertIn("docs/page.md: CRLF", str(caught.exception), "the candidate's -text is ignored")

    def test_nothing_from_the_pull_request_is_executed(self) -> None:
        marker = (self.tmp / "executed").as_posix()
        source = f"open({marker!r}, 'w').write('ran')"
        payload = f"{source}\n".encode()
        command = shlex.join([Path(sys.executable).as_posix(), "-c", source])
        # A JSON string is a valid YAML double-quoted scalar, so the candidate
        # configuration parses and its hook would really run if anything ran it.
        candidate_config = (
            "repos:\n  - repo: local\n    hooks:\n      - id: trailing-whitespace\n"
            "        name: trailing-whitespace\n"
            f"        entry: {json.dumps(command)}\n"
            "        language: system\n"
        ).encode()
        # Control: the entry reads back as the command, and the command writes the
        # marker, so the canary can fire. Without this a broken hook would never run
        # and the final assertion would pass for the wrong reason.
        (entry_line,) = [line for line in candidate_config.decode().splitlines() if "entry:" in line]
        self.assertEqual(json.loads(entry_line.split("entry:", 1)[1]), command)
        subprocess.run(shlex.split(command), check=True)
        self.assertTrue(Path(marker).exists(), "the canary command does not write its marker")
        Path(marker).unlink()
        repo, base, head = self._repo(
            {"README": b"base\n"},
            {
                admit_paths.PRE_COMMIT_CONFIG: candidate_config,
                "pre_commit.py": payload,
                "pre_commit/__init__.py": payload,
                "pre_commit/__main__.py": payload,
                "docs/new.md": b"# New \n",
                "docs/clean.md": b"# Clean\n",
            },
        )
        with self.assertRaises(AdmitError) as caught:
            admit_paths.check_rewriting_hooks(repo, base, head, ["docs/new.md"])
        self.assertEqual(caught.exception.code, "ADMIT_HOOKS_WOULD_REWRITE")
        admit_paths.check_rewriting_hooks(repo, base, head, ["docs/clean.md", "pre_commit/__main__.py"])
        self.assertFalse(Path(marker).exists(), "a pull request's hook or pre_commit module ran")
        self.assertEqual(git(repo, "status", "--porcelain"), "", "nothing was checked out or rewritten")

    def test_an_unreadable_base_configuration_is_refused(self) -> None:
        for config in (
            "repos:\n  - repo: x\n    hooks:\n      - id: trailing-whitespace\n        exclude: \"a\\.md\"\n",
            "repos:\n  - repo: x\n    hooks:\n      - id: trailing-whitespace\n      - id: trailing-whitespace\n",
            "exclude: ^(unclosed\n",
            "exclude: [a, b]\n",
        ):
            with self.subTest(config=config), self.assertRaises(AdmitError) as caught:
                admit_paths.rewriting_hook_exclusions(config)
            self.assertEqual(caught.exception.code, "ADMIT_HOOKS_CONFIG_INVALID")

    def test_a_declaration_form_the_reader_does_not_read_is_refused_not_skipped(self) -> None:
        """pre-commit runs a hook declared in any valid YAML form; the reader reads only ``- id: x``.

        Each form below makes pre-commit strip the trailing space of ``docs/a.md`` (review of
        #2720, L1). Read as "not declared", the rule was skipped and the file admitted.
        """
        repo_head = (
            "repos:\n  - repo: https://github.com/pre-commit/pre-commit-hooks\n    rev: v6.0.0\n"
        )
        forms = {
            "id-second-key": repo_head + "    hooks:\n      - name: trim\n        id: trailing-whitespace\n",
            "flow-sequence": repo_head + "    hooks: [{id: trailing-whitespace}, {id: end-of-file-fixer}]\n",
            "quoted-key": repo_head + '    hooks:\n      - "id": trailing-whitespace\n',
            "space-before-colon": repo_head + "    hooks:\n      - id : trailing-whitespace\n",
            "hash-in-a-quoted-scalar": repo_head + "    hooks: [{name: 'a # b', id: trailing-whitespace}]\n",
            # Round 2 of the review: a double-quoted escape spells the id without its text, and a
            # stray quote in a plain scalar must not hide a later declaration.
            "escape-x2d-later-key": repo_head + '    hooks:\n      - name: trim\n        id: "trailing\\x2dwhitespace"\n',
            "escape-u002d-flow": repo_head + '    hooks: [{id: "trailing\\u002dwhitespace"}]\n',
            "escaped-line-break": repo_head + '    hooks:\n      - name: trim\n        id: "trailing-\\\n          whitespace"\n',
            "stray-apostrophe": repo_head + "    hooks:\n      - id: check-yaml\n        name: rock 'n roll\n"
                                "      - {name: \"it's # tidy\", id: trailing-whitespace}\n",
            "stray-double-quote": repo_head + '    hooks:\n      - id: check-yaml\n        name: say "cheese\n'
                                  "      - {name: 'a \" # b', id: trailing-whitespace}\n",
            "only-in-a-comment": repo_head + "    hooks:\n      - id: check-yaml  # unlike trailing-whitespace\n",
        }
        for name, config in forms.items():
            with self.subTest(form=name):
                repo, base, head = self._repo(
                    {admit_paths.PRE_COMMIT_CONFIG: config.encode()}, {"docs/a.md": b"# A \n"}, name=name,
                )
                with self.assertRaises(AdmitError) as caught:
                    admit_paths.check_rewriting_hooks(repo, base, head, ["docs/a.md"])
                self.assertEqual(caught.exception.code, "ADMIT_HOOKS_CONFIG_INVALID")
                self.assertIn("trailing-whitespace", str(caught.exception))

        # A rewriting hook named nowhere is not declared: no hook runs, and the file is admitted.
        config = repo_head + "    hooks:\n      - id: check-yaml  # no fixer here\n"
        repo, base, head = self._repo(
            {admit_paths.PRE_COMMIT_CONFIG: config.encode()}, {"docs/a.md": b"# A \n"}, name="not-named",
        )
        self.assertEqual(admit_paths.check_rewriting_hooks(repo, base, head, ["docs/a.md"]),
                         list(admit_paths.REWRITING_HOOKS))
        # A hook read as `- id: x` may be mentioned elsewhere: its id is not searched for.
        _top, hooks = admit_paths.rewriting_hook_exclusions(
            repo_head + "    hooks:\n      # trailing-whitespace keeps imports as recorded\n"
            "      - id: trailing-whitespace\n        name: trailing-whitespace\n"
        )
        self.assertEqual(set(hooks), {"trailing-whitespace"})

    def test_the_repository_configuration_names_no_undeclared_hook_and_holds_no_escape(self) -> None:
        """The two refusals above never fire on the repository's own configuration."""
        config = (ROOT / admit_paths.PRE_COMMIT_CONFIG).read_text(encoding="utf-8")
        _top, hooks = admit_paths.rewriting_hook_exclusions(config)
        self.assertEqual(set(hooks), {"trailing-whitespace", "end-of-file-fixer"})
        self.assertFalse([line for line in config.splitlines() if '"' in line and "\\" in line])
        for hook_id in hooks:
            (line,) = [line for line in config.splitlines() if hook_id in line]
            self.assertEqual(line.strip(), f"- id: {hook_id}")

    def test_a_binary_name_under_minus_text_is_admitted_with_mixed_line_ending_declared(self) -> None:
        """The CRLF in a ``-text`` path is rewritten by the declared hook only when pre-commit types it text.

        ``logo.png`` (binary by name, CRLF text inside) under ``*.png -text``: Git stores it as it is
        and the ``types: [text]`` hook skips a ``.png``, so neither rewrites it and it is admitted
        (main refused it). ``page.md`` under ``*.md -text`` is still refused: the hook rewrites it.
        """
        self._name_tags()
        config = (
            "repos:\n  - repo: https://github.com/pre-commit/pre-commit-hooks\n    rev: v6.0.0\n    hooks:\n"
            + "".join(f"      - id: {hook}\n" for hook in admit_paths.REWRITING_HOOKS)
        )
        repo, base, head = self._repo(
            {admit_paths.PRE_COMMIT_CONFIG: config.encode(), ".gitattributes": b"*.png -text\n*.md -text\n"},
            {"assets/logo.png": b"a\r\nb\r\n", "docs/page.md": b"a\r\nb\r\n"},
            unfiltered_head=True,
        )
        check = admit_paths.check_rewriting_hooks
        self.assertEqual(check(repo, base, head, ["assets/logo.png"]), list(admit_paths.REWRITING_HOOKS))
        with self.assertRaises(AdmitError) as caught:
            check(repo, base, head, ["docs/page.md"])
        self.assertIn("docs/page.md: CRLF or CR line endings (the repository stores text with LF) (mixed-line-ending)",
                      str(caught.exception))

    #: identify 2.6.20's ``tags_from_filename`` for the names below (checked against the
    #: installed package when there is one).
    _NAME_TAGS = {
        "data.jar": {"binary", "jar", "zip"},
        "figure.eps": {"binary", "eps"},
        "logo.png": {"binary", "image", "png"},
        "page.md": {"text", "markdown"},
        "Dockerfile.png": {"binary", "dockerfile", "image", "png", "text"},
    }

    def _name_tags(self) -> None:
        installed = admit_paths._identify_filename_tags("x.txt") is not None
        for name, tags in self._NAME_TAGS.items():
            if installed:
                self.assertEqual(admit_paths._identify_filename_tags(name), tags, name)
        self.enterContext(mock.patch.object(
            admit_paths, "_identify_filename_tags",
            side_effect=lambda path: set(self._NAME_TAGS[PurePosixPath(path).name]),
        ))

    def test_the_line_ending_rule_follows_git_not_the_file_name(self) -> None:
        """Git normalizes CRLF in a path its attributes leave as text, whatever ``identify`` says the name is.

        The repository's ``* text=auto eol=lf`` leaves ``.jar`` and ``.eps`` to Git's content test,
        so a text ``.jar`` with CRLF is rewritten by ``git add --renormalize`` (review of #2720, L2).
        """
        self._name_tags()
        base = {
            admit_paths.PRE_COMMIT_CONFIG: (ROOT / admit_paths.PRE_COMMIT_CONFIG).read_bytes(),
            ".gitattributes": (ROOT / ".gitattributes").read_bytes(),
        }
        head_files = {
            "assets/data.jar": b"a\r\nb\r\n",
            "assets/figure.eps": b"%!PS-Adobe-3.0 EPSF-3.0\r\n%%EOF\r\n",
            "assets/real/data.jar": b"PK\x03\x04\x14\x00\x00\x00\x08\x00\r\n\x00\x00 \n",
            "assets/logo.png": b"text \r\nonly\r\n",
            "docs/page.md": b"a\r\nb\r\n",
        }
        repo, base_sha, head = self._repo(base, head_files, unfiltered_head=True)
        for path, data in head_files.items():
            self.assertEqual(git_bytes(repo, "cat-file", "blob", f"{head}:{path}"), data, "the blob keeps its CRLF")
        check = admit_paths.check_rewriting_hooks
        for path in ("assets/data.jar", "assets/figure.eps", "docs/page.md"):
            with self.subTest(path=path):
                with self.assertRaises(AdmitError) as caught:
                    check(repo, base_sha, head, [path])
                self.assertEqual(caught.exception.code, "ADMIT_HOOKS_WOULD_REWRITE")
                self.assertIn(f"{path}: CRLF or CR line endings", str(caught.exception))
                self.assertIn("(Git text normalization; convert it to LF)", str(caught.exception))
        # Bytes that are not text, under a binary name: neither Git nor the hooks touch them.
        self.assertEqual(check(repo, base_sha, head, ["assets/real/data.jar"]), list(admit_paths.REWRITING_HOOKS))
        # *.png is binary in the repository's attributes, so Git leaves the CRLF, and the hooks skip a .png.
        self.assertEqual(check(repo, base_sha, head, ["assets/logo.png"]), list(admit_paths.REWRITING_HOOKS))
        self.assertEqual(admit_paths.rewriting_hook_findings(b"a \r\nb\r\n", "assets/data.jar"),
                         {"mixed-line-ending": "CRLF or CR line endings (the repository stores text with LF)"},
                         "the name still keeps the three other rules away, as it keeps the hooks away")

    def test_a_name_identify_tags_both_text_and_binary_is_text(self) -> None:
        """``Dockerfile.png`` is tagged both ``text`` and ``binary``: the text hooks run on it.

        pre-commit selects a hook's files with ``tags >= types``, so a ``types: [text]`` hook runs
        on any file carrying the ``text`` tag, whatever else it carries; the review's ground truth
        saw the pinned hooks rewrite this name. The text tag therefore wins over the binary one.
        """
        self._name_tags()
        self.assertTrue(admit_paths.hook_file_is_text("Dockerfile.png", b"\x89PNG\r\n\x1a\n\x00"))
        self.assertEqual(set(admit_paths.rewriting_hook_findings(b"FROM scratch \n", "Dockerfile.png")),
                         {"trailing-whitespace"})
        repo, base, head = self._repo({"README": b"base\n"}, {"Dockerfile.png": b"FROM scratch \n"})
        with self.assertRaises(AdmitError) as caught:
            admit_paths.check_rewriting_hooks(repo, base, head, ["Dockerfile.png"])
        self.assertIn("Dockerfile.png: trailing whitespace on line 1 (trailing-whitespace)", str(caught.exception))

    def test_the_repository_configuration_is_read(self) -> None:
        config = (ROOT / admit_paths.PRE_COMMIT_CONFIG).read_text(encoding="utf-8")
        top, hooks = admit_paths.rewriting_hook_exclusions(config)
        assert top is not None
        self.assertTrue(top.search("third_party/lib/x.c"))
        self.assertFalse(top.search("tools/admit_paths.py"))
        self.assertTrue(hooks["trailing-whitespace"].search("src/core/nk_psp_aes.c"))
        self.assertTrue(hooks["end-of-file-fixer"].search("src/rt/minimp3/LICENSE"))
        self.assertFalse(hooks["end-of-file-fixer"].search("tools/admit_paths.py"))

    def test_the_gudea_licence_keeps_its_recorded_whitespace_under_tests(self) -> None:
        """The Gudea OFL text is an upstream copy with trailing whitespace on record.

        The exclusion names the text where it lives, under ``tests/fixtures/``, and no longer
        at the root ``fixtures/`` folder it moved from.
        """
        config = (ROOT / admit_paths.PRE_COMMIT_CONFIG).read_text(encoding="utf-8")
        _top, hooks = admit_paths.rewriting_hook_exclusions(config)
        self.assertTrue(hooks["trailing-whitespace"].search("tests/fixtures/fonts/gudea/OFL.txt"))
        self.assertFalse(hooks["trailing-whitespace"].search("tests/fixtures/fonts/gudea/PIN.json"))
        self.assertFalse(hooks["trailing-whitespace"].search("fixtures/fonts/gudea/OFL.txt"))
        data = (ROOT / "tests" / "fixtures" / "fonts" / "gudea" / "OFL.txt").read_bytes()
        self.assertIn("trailing-whitespace", admit_paths.rewriting_hook_findings(data, "tests/fixtures/fonts/gudea/OFL.txt"),
                      "the exclusion is only needed while the text has trailing whitespace")

    def test_no_rewriting_hook_exclusion_names_a_path_the_top_level_exclusion_already_removes(self) -> None:
        """An alternative behind the top-level ``exclude`` can never match, and reads as a rule that is not one.

        Covers the exclusions of the byte-rewriting hooks (``REWRITING_HOOKS``), the ones this
        module reads. Each is one ``^(a|b|...)$`` list; another shape fails here instead of
        passing unread.
        """
        config = (ROOT / admit_paths.PRE_COMMIT_CONFIG).read_text(encoding="utf-8")
        top, hooks = admit_paths.rewriting_hook_exclusions(config)
        assert top is not None
        for hook, pattern in sorted(hooks.items()):
            if pattern is admit_paths._NO_EXCLUSION:
                continue
            body = re.fullmatch(r"\^\((.*)\)\$", pattern.pattern)
            self.assertIsNotNone(body, f"{hook}: this test reads only exclusions of the form ^(a|b)$")
            assert body is not None
            for alternative in body.group(1).split("|"):
                sample = alternative.replace(".*", "x").replace("\\", "")
                with self.subTest(hook=hook, alternative=alternative):
                    self.assertTrue(pattern.search(sample), "the sample path must be one the alternative matches")
                    self.assertFalse(top.search(sample))


class RecompJsonRegressionTest(unittest.TestCase):
    """Replay the 2026-10-22 ``.recomp.json`` admission and require byte-identical output.

    The manual run took a pull request head that also changed
    ``tools/tree_lint_allow.json`` (``CANDIDATE_TREE_STALE``) and first wrote the
    wrong class (``ADMISSION_CLASS_MISMATCH``).  The tool starts from that same
    head and must produce the final records, the same candidate tree and the
    same generated controls without either correction.
    """

    BASE = "eccf84caa1820bbd0e01e2ccb1f7ac18e5484ae1"
    PR_HEAD = "727ee24aae195a7e33f85cc6c2b05fb6468e5612"
    ADMITTED = "cd82b3b109124bd63a4c6a842b48eae109c348ed"
    #: The historical admitted profile, written before the canonical path-list order existed.
    PROFILE_SHA = "427ea6ad58dfc629110c7aa3652dee5a167043f3d5b8b29850962c9e596ee6c7"
    ADMISSION = "docs/provenance/admissions/admission-recomp-fyi-listing-2026-10-22.json"

    def setUp(self) -> None:
        self.enterContext(offline_git())
        authority = os.environ.get("NK_PRIVATE_AUTHORITY")
        if not authority or not (Path(authority) / admit_paths.TRUSTED_LEDGER).is_file():
            self.skipTest("NOT_RUN: set NK_PRIVATE_AUTHORITY to the private authority checkout")
        require_local_history(
            ROOT, (self.BASE, self.PR_HEAD, self.ADMITTED), label="2026-10-22 public admission replay",
            hosted_required=False, ranges=(f"{self.BASE}..{self.PR_HEAD}",),
        )
        self.authority = Path(authority)
        # The private replay searches path history and checks out the admission's
        # parent, so it needs the authority's historical trees as well as HEAD.
        require_local_history(
            self.authority, ("HEAD",), label="private admission replay",
            hosted_required=False, walk=True,
        )

    def test_records_and_controls_are_byte_identical(self) -> None:
        # The private commit that added the admission, and its latest form. Since #1673 the
        # policy delta is the V4 record, not the historical nested candidate/baseline pair.
        added = git(self.authority, "log", "--diff-filter=A", "--format=%H", "--", self.ADMISSION).splitlines()[-1]
        latest = git(self.authority, "log", "-1", "--format=%H", "--", self.ADMISSION)
        expected = {self.ADMISSION: subprocess.run(["git", "show", f"{latest}:{self.ADMISSION}"], cwd=self.authority,
                                                   capture_output=True, check=True).stdout}
        basis = json.loads(expected[self.ADMISSION])["approval_basis"]

        fixture_root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.enterContext(mock.patch.dict(os.environ, GIT_ENV))
        pr = fixture_root / "pr"
        git(fixture_root, "clone", "-q", "--shared", "--no-checkout", str(ROOT), str(pr))
        git(pr, "checkout", "-q", "-b", "docs/recomp-fyi-listing-20261022", self.PR_HEAD)
        private = fixture_root / "private"
        git(fixture_root, "clone", "-q", "--shared", "--no-checkout", str(self.authority), str(private))
        git(private, "checkout", "-q", "-B", "main", f"{added}^")

        result = admit_paths.admit(
            pr_worktree=pr, paths=[".recomp.json"], approval_basis=basis, private_repo=private,
            base=self.BASE, date="2026-10-22", scratch_root=fixture_root,
        )

        self.assertEqual(result["records"], [self.ADMISSION, result["policy_delta_record"]])
        self.assertEqual((private / self.ADMISSION).read_bytes(), expected[self.ADMISSION])
        self.assertEqual(
            verifier.policy_delta_key_v4(repo=pr, base_rev=self.BASE, candidate_rev=result["admission_commit"]),
            Path(result["policy_delta_record"]).stem,
        )
        self.assertEqual(result["statements"], [{"path": ".recomp.json", "classification": "reviewed_configuration"}])
        # The historical profile (sha256 PROFILE_SHA) predates the canonical path-list order; the
        # admission now writes its canonical form, so compare the profile in that form.
        profile = "assets/public_source_profile.json"
        historical_profile = json.loads(git(pr, "show", f"{self.ADMITTED}:{profile}"))
        self.assertEqual(git_bytes(pr, "show", f"{result['admission_commit']}:{profile}"),
                         provenance_ledger.canonical_profile_bytes(historical_profile))
        # The admission commit equals the historical one except for the profile above and its
        # ledger, which is now the claims form of the historical (hashed) ledger.
        ledger = "assets/public_provenance_ledger.json"
        listing = {
            commit: dict(line.split("\t", 1)[::-1] for line in git(pr, "ls-tree", "-r", commit).splitlines())
            for commit in (result["admission_commit"], self.ADMITTED)
        }
        ours, theirs = (listing[commit] for commit in (result["admission_commit"], self.ADMITTED))
        self.assertEqual(set(ours), set(theirs))
        # PUBLIC_EXPORT.json records the profile digest, so it follows the profile.
        self.assertEqual(sorted(path for path in ours if ours[path] != theirs[path]),
                         sorted([ledger, profile, "PUBLIC_EXPORT.json"]))
        historical = json.loads(git(pr, "show", f"{self.ADMITTED}:{ledger}"))
        self.assertEqual(git_bytes(pr, "show", f"{result['admission_commit']}:{ledger}"),
                         provenance_ledger.claims_ledger_bytes(historical))


class MissingAuthorityTest(unittest.TestCase):
    def test_a_missing_authority_is_refused_with_a_code(self) -> None:
        # A fork's first admission names an authority it has not seeded yet (docs/FORKING.md).
        with tempfile.TemporaryDirectory(prefix="nk-admit-missing-") as scratch:
            with self.assertRaises(AdmitError) as caught:
                admit_paths._authority_inputs(Path(scratch) / "no-authority-here")
        self.assertEqual(caught.exception.code, "AUTHORITY_MISSING")
        self.assertIn("tools/fork_init.py", str(caught.exception))


if __name__ == "__main__":
    unittest.main()
