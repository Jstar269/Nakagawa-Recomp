#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Generate the public provenance controls with the hosted attestation logic.

Stage the intended candidate changes first. The trusted base defaults to the
merge-base of HEAD and origin/main; set ``PROVENANCE_BASE_SHA`` when the exact
pull-request base differs. The detailed authority remains external and is
never synthesized by this command.

The refresh follows the hosted rule. When the profile differs from the base and
no ``--policy-delta-authority`` is given, it looks up the V4 policy delta the
hosted attestation would fetch, ``policy-deltas-v4/<selector sha256>.json``
beside the trusted ledger in the external authority checkout. A public path may
be added or removed only when the generator has verified a V3 or V4 authority
that approves exactly that path. Every refresh then replays the hosted verdict
on the tree it is about to stage and refuses on any fatal finding. So an
admitted pull request refreshes on whatever base it has merged, and no
admission commit is needed as its base.

The refresh is stricter than the hosted check in one place: a tracked path the
base did not carry refuses unless the delta lists it in ``include_added``, even
when the delta newly excludes it. The hosted check decides that case.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path, PurePosixPath
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
LEDGER = "assets/public_provenance_ledger.json"
EXPORT = "PUBLIC_EXPORT.json"
POLICY = "assets/public_source_profile.json"
#: Where ``--trusted-ledger`` sits in the authority checkout; the V4 deltas sit beside it.
TRUSTED_LEDGER = "docs/provenance/IMPLEMENTATION_PROVENANCE.json"
#: The identity and dates of the unreferenced commit the hosted verdict is replayed on.
_REPLAY_IDENTITY = {
    "GIT_AUTHOR_NAME": "provenance refresh replay",
    "GIT_AUTHOR_EMAIL": "provenance-refresh@nakagawa-recomp.invalid",
    "GIT_AUTHOR_DATE": "1970-01-01T00:00:00Z",
    "GIT_COMMITTER_NAME": "provenance refresh replay",
    "GIT_COMMITTER_EMAIL": "provenance-refresh@nakagawa-recomp.invalid",
    "GIT_COMMITTER_DATE": "1970-01-01T00:00:00Z",
}

try:
    from . import provenance_attest_verify as verifier
    from . import provenance_ledger
    from .nk_core.git_isolation import isolated_git_env
except ImportError:
    import provenance_attest_verify as verifier  # type: ignore[no-redef]
    import provenance_ledger  # type: ignore[no-redef]
    from nk_core.git_isolation import isolated_git_env  # type: ignore[no-redef]


def _run(repo: Path, *args: str, capture: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(
        list(args),
        cwd=repo,
        env=isolated_git_env(root=repo),
        text=True,
        capture_output=capture,
        check=False,
    )


def _base_commit(repo: Path, requested: str | None) -> str:
    if requested:
        if len(requested) != 40 or any(character not in "0123456789abcdef" for character in requested):
            raise verifier.VerifyError(
                "TRUSTED_BASE_REQUIRED", "the provenance base must be a full 40-character commit SHA",
            )
        return verifier._rev_commit(repo, requested)
    result = _run(repo, "git", "merge-base", "HEAD", "origin/main")
    value = result.stdout.strip()
    if result.returncode or len(value) != 40 or any(character not in "0123456789abcdef" for character in value):
        raise verifier.VerifyError(
            "TRUSTED_BASELINE_MISSING",
            "cannot resolve a trusted base; set PROVENANCE_BASE_SHA to the exact base commit",
        )
    returned: str = value
    return returned


def _profile_document(repo: Path, rev: str, *, code: str, label: str, workdir: Path) -> dict | None:
    """The publication profile at ``rev`` (a commit or a tree), or ``None`` when it has none.

    It is validated as the generator validates it, so a malformed profile refuses with the
    generator's code before anything reads its path lists."""
    result = subprocess.run(
        ["git", "cat-file", "blob", f"{rev}:{POLICY}"], cwd=repo,
        env=isolated_git_env(root=repo), capture_output=True, check=False,
    )
    if result.returncode:
        return None
    verifier._load_policy_bytes(result.stdout, workdir, f"{label.replace(' ', '_')}.json", code=code)
    document: dict = verifier.strict_json(result.stdout, code=code, label=label)
    return document


def policy_delta_v4_beside(
    *, repo: Path, base_commit: str, candidate_tree: str, trusted_ledger: Path, workdir: Path,
) -> Path | None:
    """The V4 authority the hosted attestation would fetch for this profile change, if present.

    The hosted workflow names the file after ``policy_delta_v4_key`` of the base and candidate
    profiles and fetches it from the authority's ``docs/provenance/policy-deltas-v4/``; locally
    that directory sits beside the trusted ledger, outside the candidate repository. The name
    only selects: the generator derives the whole document again from the trusted ledger and
    the candidate and requires the file's bytes to equal it, as the hosted verifier does.
    Returns ``None`` when the profile is unchanged or no such file exists. ``workdir`` holds the
    copies the profile validation reads.
    """
    baseline = _profile_document(
        repo, base_commit, code="TRUSTED_POLICY_INVALID", label="trusted policy", workdir=workdir,
    )
    candidate = _profile_document(
        repo, candidate_tree, code="CANDIDATE_POLICY_INVALID", label="candidate policy", workdir=workdir,
    )
    if baseline is None or candidate is None or baseline == candidate:
        return None
    try:
        key = provenance_ledger.policy_delta_v4_key(baseline, candidate)
    except provenance_ledger.RefreshError as error:
        raise verifier.VerifyError(error.code, str(error)) from error
    # As the hosted lookup: the name of the whole change (an admission made before the test-file
    # class rule), then the name of what the rule leaves (one made with it). When the rule leaves
    # nothing, no authority is needed and none is looked up.
    residual = verifier.residual_v4_key(
        base_blobs=verifier.read_tree(repo, verifier._rev_tree(repo, base_commit)),
        candidate_blobs=verifier.read_tree(repo, verifier._rev_tree(repo, candidate_tree)),
    )
    if residual == "none":
        return None
    relative = PurePosixPath(provenance_ledger.POLICY_DELTA_V4_DIR).relative_to(PurePosixPath(TRUSTED_LEDGER).parent)
    for name in dict.fromkeys((key, residual)):
        found = trusted_ledger.parent.joinpath(*relative.parts, f"{name}.json")
        if found.is_file():
            external: Path = verifier._external_input(found, repo=repo, label="policy delta authority")
            return external
    return None


def _tree_with_controls(repo: Path, candidate_tree: str, controls: dict[str, bytes], index: Path) -> str:
    """``candidate_tree`` with the generated controls in place, built in a scratch index."""
    env = isolated_git_env(root=repo)
    env["GIT_INDEX_FILE"] = str(index)

    def git(*args: str, data: bytes | None = None) -> str:
        result = subprocess.run(
            ["git", *args], cwd=repo, env=env, input=data, capture_output=True, check=False,
        )
        if result.returncode:
            raise verifier.VerifyError("GIT_ERROR", f"git {args[0]} failed while building the replay tree")
        return result.stdout.decode("ascii").strip()

    git("read-tree", candidate_tree)
    for path, raw in sorted(controls.items()):
        listed = git("ls-tree", candidate_tree, "--", path)
        mode = listed.split(" ", 1)[0] if listed else "100644"
        blob = git("hash-object", "-w", "--stdin", data=raw)
        git("update-index", "--add", "--cacheinfo", f"{mode},{blob},{path}")
    return git("write-tree")


def _replay_hosted_verdict(
    *,
    repo: Path,
    base_commit: str,
    controls: verifier.EphemeralControls,
    trusted_ledger: Path,
    trusted_baseline: Path,
    trusted_candidate_policy: Path | None,
    policy_delta_authority: Path | None,
    workdir: Path,
) -> None:
    """Run the hosted ephemeral verdict on the tree this refresh would stage; refuse on any fatal finding.

    The tree is the candidate with the generated ledger and export in place, recorded as an
    unreferenced child of the base, so the verifier reads it as it reads a pull-request head,
    under the immutable-revision rule the workflow sets.
    """
    tree = _tree_with_controls(
        repo, controls.candidate_tree,
        {LEDGER: controls.committed_ledger_bytes, EXPORT: controls.generated_export_bytes},
        workdir / "replay.index",
    )
    made = subprocess.run(
        ["git", "commit-tree", tree, "-p", base_commit, "-m", "provenance refresh: hosted verdict replay"],
        cwd=repo, env={**isolated_git_env(root=repo), **_REPLAY_IDENTITY},
        text=True, capture_output=True, check=False,
    )
    commit = made.stdout.strip()
    if made.returncode or len(commit) != 40:
        raise verifier.VerifyError("GIT_ERROR", "could not record the tree for the hosted verdict replay")
    verdict = verifier.verify_ephemeral(
        repo=repo,
        candidate_rev=commit,
        base_rev=base_commit,
        trusted_ledger=trusted_ledger,
        trusted_baseline=trusted_baseline,
        output_dir=workdir / "hosted-replay",
        trusted_candidate_policy=trusted_candidate_policy,
        policy_delta_authority=policy_delta_authority,
        require_immutable_revisions=True,
    )
    fatal = sorted({
        f"{finding['code']} {finding['path']}".strip()
        for finding in verdict["findings"] if finding["fatal"]
    })
    if verdict["verdict"] != "pass" or fatal:
        raise verifier.VerifyError(
            "REFRESH_HOSTED_VERDICT_FAIL",
            "the hosted attestation would fail the refreshed tree: " + ", ".join(fatal or ["no pass verdict"]),
        )


def generate_controls(
    *,
    repo: Path,
    base_rev: str,
    candidate_tree: str,
    trusted_ledger: Path,
    workdir: Path,
    trusted_candidate_policy: Path | None = None,
    policy_delta_authority: Path | None = None,
) -> verifier.EphemeralControls:
    """Call the same generator used by the hosted ephemeral verifier.

    With neither ``policy_delta_authority`` nor ``trusted_candidate_policy``, a changed profile
    selects the V4 authority beside ``trusted_ledger`` (:func:`policy_delta_v4_beside`).
    """

    repo = repo.resolve()
    # A V3 authority comes alone; a V1/V2 authority with its blessed candidate policy. The
    # generator below enforces which.
    trusted_ledger = verifier._external_input(
        trusted_ledger, repo=repo, label="trusted detailed ledger",
    )
    if trusted_candidate_policy is not None:
        trusted_candidate_policy = verifier._external_input(
            trusted_candidate_policy, repo=repo, label="trusted candidate policy",
        )
    if policy_delta_authority is not None:
        policy_delta_authority = verifier._external_input(
            policy_delta_authority, repo=repo, label="policy delta authority",
        )
    workdir = workdir.resolve()
    if verifier._path_is_within(workdir, repo):
        raise verifier.VerifyError(
            "OUTPUT_CANDIDATE_CONTROLLED", "refresh scratch must live outside the candidate repository",
        )
    if workdir.exists() and not workdir.is_dir():
        raise verifier.VerifyError("OUTPUT_INVALID", "refresh scratch path is not a directory")
    base_commit = verifier._rev_commit(repo, base_rev)
    if policy_delta_authority is None and trusted_candidate_policy is None:
        policy_delta_authority = policy_delta_v4_beside(
            repo=repo, base_commit=base_commit, candidate_tree=candidate_tree, trusted_ledger=trusted_ledger,
            workdir=workdir / "lookup-inputs",
        )
    # The same authority-generated baseline the hosted attestation uses; the
    # base commit's committed ledger is not an input.
    baseline_bytes = verifier.generate_authority_baseline(
        repo=repo, base_rev=base_commit, trusted_ledger=trusted_ledger,
        workdir=workdir / "baseline-scratch",
    )
    baseline_path = workdir / "inputs" / "trusted-baseline.json"
    trusted_paths = {trusted_ledger.resolve()}
    if trusted_candidate_policy is not None:
        trusted_paths.add(trusted_candidate_policy.resolve())
    if policy_delta_authority is not None:
        trusted_paths.add(policy_delta_authority.resolve())
    if baseline_path.resolve() in trusted_paths:
        raise verifier.VerifyError(
            "OUTPUT_TRUSTED_INPUT_COLLISION", "refresh scratch would overwrite a trusted input",
        )
    if baseline_path.exists():
        raise verifier.VerifyError("OUTPUT_FILE_COLLISION", "refresh scratch already contains its baseline file")
    workdir.mkdir(parents=True, exist_ok=True)
    baseline_path.parent.mkdir(parents=True, exist_ok=True)
    baseline_path.write_bytes(baseline_bytes)
    controls = verifier.generate_ephemeral_controls(
        repo=repo,
        candidate_tree=candidate_tree,
        base_rev=base_commit,
        trusted_ledger=trusted_ledger,
        trusted_baseline=baseline_path,
        workdir=workdir,
        trusted_candidate_policy=trusted_candidate_policy,
        policy_delta_authority=policy_delta_authority,
        # A producer writes the label set the generators emit, whatever set the base carried.
        label_set=provenance_ledger.PUBLIC_LABEL_SET,
    )
    if (
        controls.candidate_blobs.get(verifier.POLICY_PATH)
        != controls.base_blobs.get(verifier.POLICY_PATH)
        and controls.policy_delta is None
    ):
        raise verifier.VerifyError(
            "POLICY_DELTA_AUTHORITY_REQUIRED",
            "a changed publication profile needs its policy delta authority: none was passed, and no V4 "
            "delta named after this profile change sits beside the trusted ledger",
        )
    changed = sorted(
        path for path in set(controls.base_blobs) | set(controls.candidate_blobs)
        if path not in verifier.CONTROL_PATHS | {verifier.POLICY_PATH}
        and controls.base_blobs.get(path) != controls.candidate_blobs.get(path)
    )
    added = {path for path in changed if path not in controls.base_blobs}
    removed = {path for path in changed if path not in controls.candidate_blobs}
    if added or removed:
        # The hosted rule: an added or removed path needs a V3 or V4 authority that the generator
        # has just verified against the trusted ledger and this candidate, and that approves this
        # exact path. A V1/V2 record binds no claim and no bytes, so it never qualifies.
        delta = controls.policy_delta
        derived = (
            delta is not None
            and trusted_candidate_policy is None
            and policy_delta_authority is not None
            and provenance_ledger.is_derived_policy_delta(policy_delta_authority.read_bytes())
        )
        # A test file the trusted test-file class rule admits needs no authority (the generator
        # took it out of the profile change before checking one).
        added -= set(controls.rule_test_added)
        removed -= set(controls.rule_test_removed)
        if not added and not removed:
            unapproved = []
        elif delta is None or not derived:
            unapproved = sorted(added | removed)
        else:
            unapproved = sorted((added - set(delta["include_added"])) | (removed - set(delta["include_removed"])))
        if unapproved:
            raise verifier.VerifyError(
                "REFRESH_NEW_PATH_REQUIRES_ADMISSION",
                "a tracked path the base did not carry, or one the candidate drops, needs an admitted V3 or V4 "
                "policy delta that lists it in include_added or include_removed: "
                + ", ".join(unapproved),
            )
    present = [path for path in changed if path not in removed]
    if not set(present) <= {entry["path"] for entry in controls.generated_ledger["entries"]}:
        raise verifier.VerifyError(
            "REFRESH_PATH_NOT_PUBLIC", "changed paths must all be present in the trusted public scope",
        )
    for path in present:
        record_finding = verifier._exact_record_finding_for_change(
            path,
            base_blobs=controls.base_blobs,
            candidate_blobs=controls.candidate_blobs,
            exact_records=controls.exact_records,
        )
        if record_finding is not None:
            raise verifier.VerifyError(
                record_finding,
                f"changed executable/security-sensitive path lacks qualifying exact authority: {path}",
            )
    # Every refresh, not only one that adds or removes a path: the checks above cover what this
    # command can decide itself, and the hosted verdict covers the rest (a profile change that
    # leaves the tree alone, a drifted byte-identical import), so a refresh never stages controls
    # the hosted attestation would fail.
    _replay_hosted_verdict(
        repo=repo,
        base_commit=base_commit,
        controls=controls,
        trusted_ledger=trusted_ledger,
        trusted_baseline=baseline_path,
        trusted_candidate_policy=trusted_candidate_policy,
        policy_delta_authority=policy_delta_authority,
        workdir=workdir,
    )

    # The committed ledger is the claims form (#1673): ``generate_ephemeral_controls`` already
    # derived it from the same hashed generation the hosted verifier compares against, with no
    # hash and no ``refresh`` or ``admission`` block. An edit to an existing path changes no
    # claim, so for an ordinary change these bytes equal the base's. The checks above still
    # refuse any changed path without qualifying exact authority, and the hosted verifier still
    # regenerates every entry and hash from the trusted inputs. The export control written next
    # to it is the policy-derived control form, which does not depend on the ledger's bytes.
    return controls


def _policy_snapshot(repo: Path) -> tuple[bytes | None, str]:
    """The profile's working-tree bytes and its ``git ls-files -s`` index entry."""
    target = repo / POLICY
    raw = target.read_bytes() if target.is_file() else None
    entry = _run(repo, "git", "ls-files", "-s", "--", POLICY)
    if entry.returncode:
        raise verifier.VerifyError("GIT_ERROR", "cannot read the publication profile's index entry")
    return raw, entry.stdout.strip()


def _restore_policy(repo: Path, snapshot: tuple[bytes | None, str]) -> None:
    """Put the profile and its index entry back as :func:`_policy_snapshot` found them."""
    raw, entry = snapshot
    target = repo / POLICY
    if raw is None:
        target.unlink(missing_ok=True)
    else:
        target.write_bytes(raw)
    if entry:
        meta, _, _path = entry.partition("\t")
        mode, sha, _stage = meta.split(" ")
        restored = _run(repo, "git", "update-index", "--cacheinfo", f"{mode},{sha},{POLICY}")
    else:
        restored = _run(repo, "git", "update-index", "--force-remove", "--", POLICY)
    if restored.returncode:
        raise verifier.VerifyError("GIT_ERROR", "could not restore the publication profile's index entry")


def _policy_sync(repo: Path, *, apply_policy: bool) -> None:
    """Check the publication policy; with *apply_policy*, apply and stage the routine update.

    The caller restores the profile (:func:`_restore_policy`) when a later step refuses.
    """
    command = [sys.executable, "tools/policy_sync.py"]
    result = _run(repo, *command)
    if result.returncode == 0:
        return
    if not apply_policy:
        raise verifier.VerifyError(
            "POLICY_UNCLASSIFIED",
            "tracked paths need a reviewed publication-policy decision; use --apply-policy only for routine paths",
        )
    result = _run(repo, *command, "--apply")
    if result.returncode:
        raise verifier.VerifyError(
            "POLICY_SYNC_FAILED", "policy_sync refused the publication-policy update",
        )
    staged = _run(repo, "git", "add", "--", POLICY)
    if staged.returncode:
        raise verifier.VerifyError("GIT_ERROR", "could not stage the generated publication profile")


def _audit(repo: Path, *, worktree: bool) -> subprocess.CompletedProcess:
    command = [
        sys.executable, "tools/publish_audit.py", "--tracked-only", "--public-scope",
        "--provenance-self-consistency",
    ]
    if worktree:
        command.append("--worktree")
    return _run(repo, *command)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--trusted-ledger", "--implementation-ledger", dest="trusted_ledger", type=Path,
        default=os.environ.get("NK_TRUSTED_LEDGER"),
        help="external maintainer-controlled IMPLEMENTATION_PROVENANCE.json",
    )
    parser.add_argument(
        "--base", default=os.environ.get("PROVENANCE_BASE_SHA"),
        help="exact trusted base commit; defaults to merge-base(HEAD, origin/main)",
    )
    parser.add_argument(
        "--trusted-candidate-policy", type=Path,
        default=os.environ.get("PROVENANCE_TRUSTED_CANDIDATE_POLICY"),
        help="external blessed candidate publication policy for a V1/V2 policy delta (not with V3)",
    )
    parser.add_argument(
        "--policy-delta-authority", type=Path,
        default=os.environ.get("PROVENANCE_POLICY_DELTA_AUTHORITY"),
        help="external policy-delta authority: V3 or V4 alone, or V1/V2 with --trusted-candidate-policy; "
             "by default a changed profile uses the V4 delta named after it beside --trusted-ledger",
    )
    parser.add_argument(
        "--apply-policy", action="store_true",
        help="add routine unclassified tracked paths after the publication decision has been made",
    )
    args = parser.parse_args(sys.argv[1:] if argv is None else argv)

    try:
        if args.trusted_ledger is None:
            raise verifier.VerifyError(
                "TRUSTED_INPUT_MISSING", "set NK_TRUSTED_LEDGER to the external detailed authority",
            )
        repo = ROOT.resolve()
        trusted_ledger = verifier._external_input(
            args.trusted_ledger, repo=repo, label="trusted detailed ledger",
        )
        if args.trusted_candidate_policy is not None:
            verifier._external_input(
                args.trusted_candidate_policy, repo=repo, label="trusted candidate policy",
            )
        if args.policy_delta_authority is not None:
            verifier._external_input(
                args.policy_delta_authority, repo=repo, label="policy delta authority",
            )
        clean = _run(repo, "git", "diff", "--quiet")
        if clean.returncode:
            raise verifier.VerifyError(
                "CANDIDATE_INDEX_STALE", "stage intended candidate changes before provenance refresh",
            )
        base_commit = _base_commit(repo, args.base)
        if not verifier._is_ancestor(repo, base_commit, "HEAD"):
            raise verifier.VerifyError(
                "TRUSTED_BASE_NOT_ANCESTOR", "the trusted base must be an ancestor of HEAD",
            )
        # The policy apply writes and stages the profile before the controls are generated.
        # If anything up to writing the controls refuses, put the profile and its index entry
        # back, so a refused refresh leaves no half-update staged.
        policy_snapshot = _policy_snapshot(repo) if args.apply_policy else None
        try:
            _policy_sync(repo, apply_policy=args.apply_policy)
            tree = _run(repo, "git", "write-tree")
            candidate_tree = tree.stdout.strip()
            if tree.returncode or len(candidate_tree) != 40:
                raise verifier.VerifyError("CANDIDATE_TREE_INVALID", "cannot read the staged candidate tree")

            with tempfile.TemporaryDirectory(prefix="nakagawa-provenance-refresh-") as scratch:
                controls = generate_controls(
                    repo=repo,
                    base_rev=base_commit,
                    candidate_tree=candidate_tree,
                    trusted_ledger=trusted_ledger,
                    workdir=Path(scratch),
                    trusted_candidate_policy=args.trusted_candidate_policy,
                    policy_delta_authority=args.policy_delta_authority,
                )
                provenance_ledger._write_controls_atomic(
                    [
                        (repo / LEDGER, controls.committed_ledger_bytes),
                        (repo / EXPORT, controls.generated_export_bytes),
                    ],
                    code="REFRESH_OUTPUT_ERROR",
                )
        except (verifier.VerifyError, provenance_ledger.RefreshError):
            if policy_snapshot is not None:
                _restore_policy(repo, policy_snapshot)
            raise

        staged = _run(repo, "git", "add", "--", LEDGER, EXPORT)
        if staged.returncode:
            raise verifier.VerifyError("GIT_ERROR", "could not stage generated provenance controls")
        failures = []
        for label, worktree in (("index", False), ("worktree", True)):
            audit = _audit(repo, worktree=worktree)
            if audit.returncode:
                failures.append(label)
                sys.stdout.write(audit.stdout or "")
                sys.stderr.write(audit.stderr or "")
        if failures:
            print(f"provenance refresh: FAIL ({', '.join(failures)} audit leg)")
            return 1
        print("provenance refresh: OK (hosted attestation generator; controls staged)")
        return 0
    except verifier.VerifyError as error:
        print(f"provenance refresh: {error.code}: {error}", file=sys.stderr)
        return 1
    except provenance_ledger.RefreshError as error:
        print(f"provenance refresh: {error.code}: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
