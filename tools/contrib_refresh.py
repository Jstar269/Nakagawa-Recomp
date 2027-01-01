#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Refresh the two public provenance controls from the public controls alone.

``assets/public_provenance_ledger.json`` and ``PUBLIC_EXPORT.json`` are derived
from the tracked tree. The ledger records a claim (classification and evidence)
per included path, in the claims-only form (#1673): it carries no content hash,
so a change to an existing path leaves it unchanged; the hosted attestation
regenerates the hashes from the trusted authority at landing. The export
records the fields the publication policy decides; its digest, like the
tree-wide counts, is recomputed at verification time. Until #849 the only tool that
could regenerate them needed the private trusted detailed ledger, so an outside
contributor could not make their own pull request green.

This tool regenerates both files from inputs a contributor already has: the
committed public ledger, the committed publication policy, and the candidate
tree (the staged index, exactly as the maintainer's refresh and the publication
audit read it). It compares existing claims with the merge base, keeping
branch changes and picking up changes made only on main. The ledger is
written in the committed claims form (a base still on the hashed
schema-1 form is converted); the export is rebuilt through the verifier's own
``_generate_ephemeral_export`` and ``public_export.build_control_document``, so
no part of the control format is reimplemented here.

What it does and does not guarantee
-----------------------------------

It **does** reproduce, byte for byte, the two control files the maintainer's
``provenance_refresh.py`` produces for the ordinary case: a change to one or more
paths that already have public entries and whose classification is not
``unresolved``.  It never reads, writes, or needs the private trusted ledger.

It also **publishes a new test file, or drops a deleted one,** when the trusted
test-file class rule (``provenance_ledger.rule_refusal_for_test_file``) covers it: a
``tools/test_<name>.py`` unittest module under the project's own header, with no
further notice or origin wording, none of the encoded-data shapes the rule screens
for, and no file but tests and documents naming its module. A deleted test is
dropped only when the base ledger lists it under the rule. It adds
the path to ``assets/public_source_profile.json`` (or drops it), writes its ledger
entry with the class and evidence the rule gives it, and regenerates the export. No
maintainer step is needed for such a file: the hosted attestation applies the same
rule from the default branch's own copy and needs no private record for it. It
publishes a **new documentation page** the same way when the trusted documentation
class rule (``provenance_ledger.rule_refusal_for_doc_file``) covers it: a Markdown
page in ``docs/`` or an allow-listed area of it with no notice, origin or quotation
wording, quoted block, inlined data or active HTML (a removed page still needs a
maintainer). The same applies to qualifying issue forms, title manifests and
Ace packages. A new file no rule covers is still ``NEW_PUBLIC_PATH``.

It **refuses** (named code, non-zero exit, nothing written) every case it cannot
describe safely:

* ``NEW_PUBLIC_PATH`` -- a changed path has no committed public entry, so there
  is no claim to carry forward, and no class rule covers it (the refusal
  names the reason of the rule whose shape the path has);
* ``REMOVED_PUBLIC_PATH`` -- a changed path left the tree, so the refresh would
  have to decide that a published path stops being published, and it is not a
  test file the rule covers;
* ``CHANGED_PATH_NOT_PUBLIC`` -- a changed path is in neither the committed
  ledger nor the change's scope;
* ``UNRESOLVED_ENTRY`` -- the changed path's committed entry carries no resolved
  claim, so there is nothing to carry forward;
* ``CLAIM_CONFLICT`` -- both sides changed the same claim differently;
* ``POLICY_CHANGED`` -- the publication profile itself changed beyond the test files
  the rule covers, which needs the externally blessed candidate policy and
  policy-delta authority.

Usage-level refusals are separate and also fatal: ``CANDIDATE_INDEX_STALE`` (the
index has unstaged edits, so it is not the candidate the audit reads),
``TRUSTED_BASE_REQUIRED`` / ``TRUSTED_BASELINE_MISSING`` (the base or common ancestor cannot be resolved),
``CANDIDATE_TREE_INVALID`` (the staged tree is unreadable) and
``GENERATED_LEDGER_INVALID`` (the public ledger's own validator refuses the common
ancestor's ledger or the regenerated one; the detail says which fault). Exit codes: 0 refreshed
or reported under ``--check``, 1 refused with a named code, 2 the verifier rejected an
input, 3 the refreshed files could not be staged. Anything else is an unexpected failure
and is reported as the traceback it is.

It **does not** grant anything.  The public ledger it reads is candidate-editable,
so its output is an ordinary pull-request change, never a trusted generation.
The hosted **Trusted provenance attestation** re-derives the same controls from
the private authority at landing and refuses any disagreement
(``LEGACY_CONTROL_MISMATCH``), and it is the only party that can decide whether a
claim is backed.

It **cannot see** two things, because the public ledger does not carry them:

* **frozen debt** — a public entry whose claim disagrees with trusted derivation.
  The tool copies such an entry forward unchanged, exactly as an honest
  refresh would; the landing verifier reports ``CLAIM_UNBACKED`` /
  ``CLASSIFICATION_DOWNGRADE`` / ``CONTENT_UNATTESTED`` for it.
* **a changed executable/security-sensitive path with no exact trusted record** —
  the landing verifier reports ``TRUSTED_PATH_MISSING`` / ``TRUSTED_PATH_UNQUALIFIED``.

So: run this to keep your own pull request honest and green, then let the
maintainer's trusted attestation re-check it.  If it refuses, the reason is in
the output; say so in the pull request and a maintainer admits the path.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))

# Reused from the real tooling; none of these needs the trusted ledger.
import provenance_attest_verify as verifier  # noqa: E402
import provenance_ledger as ledger_tool  # noqa: E402
import public_export  # noqa: E402
from nk_core.git_isolation import isolated_git_env  # noqa: E402

LEDGER = verifier.LEDGER_PATH
EXPORT = verifier.EXPORT_PATH
POLICY = verifier.POLICY_PATH

#: Control files and the profile are never "changed paths": the profile has its
#: own refusal, and the controls are this tool's output.
_NOT_A_CHANGED_PATH = verifier.CONTROL_PATHS | {POLICY}


class RefreshRefused(RuntimeError):
    """One named refusal; the tool never proceeds past one."""

    def __init__(self, code: str, path: str, detail: str) -> None:
        super().__init__(detail)
        self.code = code
        self.path = path
        self.detail = detail


def _git(repo: Path, *args: str, check: bool = False) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", *args],
        cwd=repo,
        env=isolated_git_env(root=repo),
        capture_output=True,
        text=True,
        check=check,
    )


def _resolve_base(repo: Path, requested: str | None) -> tuple[str, str]:
    """Measure path changes from the common ancestor, but read existing claims at the tip too."""
    try:
        tip = verifier._rev_commit(repo, "origin/main" if requested is None else requested)
    except verifier.VerifyError as error:
        raise RefreshRefused("TRUSTED_BASE_REQUIRED", "", str(error)) from error
    result = _git(repo, "merge-base", "HEAD", tip)
    value = result.stdout.strip()
    if result.returncode or len(value) != 40:
        raise RefreshRefused(
            "TRUSTED_BASELINE_MISSING",
            "",
            "cannot find a common ancestor of HEAD and the base; pass --base <commit>",
        )
    return value, tip


def _claims(raw: bytes) -> dict:
    document = verifier.strict_json(raw, code="LEDGER_INVALID", label=LEDGER)
    entries = verifier._entry_map(document, code="LEDGER_INVALID", label=LEDGER)
    for path, row in entries.items():
        if not isinstance(row.get("classification"), str):
            raise RefreshRefused("LEDGER_INVALID", path, "missing or invalid classification")
    errors = ledger_tool.validate_ledger(document, require_hashes=False)
    if errors:
        raise RefreshRefused("LEDGER_INVALID", LEDGER, errors[0])
    claims: dict = ledger_tool.claims_ledger(document)
    return claims


def _merge_claims(ancestor: dict, branch: dict, base: dict) -> dict[str, dict]:
    """Select complete claims for existing paths only. Path admission stays with the profile rules."""
    ours = {row["path"]: row for row in branch["entries"]}
    theirs = {row["path"]: row for row in base["entries"]}
    changes = {}
    for old in ancestor["entries"]:
        path = old["path"]
        if path not in ours or path not in theirs:
            continue
        left, right = ours[path], theirs[path]
        if left == right == old:
            continue
        if any(row.get("classification") == "unresolved" for row in (old, left, right)):
            raise RefreshRefused("UNRESOLVED_ENTRY", path, "a maintainer must resolve the claim first")
        if left != old and right != old and left != right:
            raise RefreshRefused(
                "CLAIM_CONFLICT", path,
                "both sides changed this claim differently. Ask the maintainer to regenerate it "
                "with tools/provenance_refresh.py --trusted-ledger",
            )
        chosen = right if left == old else left
        changes[path] = chosen
        if left != right:
            side = "base" if left == old else "branch"
            print(f"Keeping {side} claim for {path} ({old.get('classification')} -> "
                  f"{chosen.get('classification')}). Only the maintainer's record and hosted attestation decide it.")
    return changes


def _changed_paths(base_blobs: dict[str, bytes], candidate_blobs: dict[str, bytes]) -> list[str]:
    """Paths whose bytes differ, excluding the profile and the two controls.

    This is the same set the verifier's ``_reconcile_refresh_audit`` computes
    inline; it is reimplemented here only because that comprehension is not
    exported.
    """
    return sorted(
        path
        for path in set(base_blobs) | set(candidate_blobs)
        if path not in _NOT_A_CHANGED_PATH
        and base_blobs.get(path) != candidate_blobs.get(path)
    )


def _rule_profile(
    base_blobs: dict[str, bytes], candidate_blobs: dict[str, bytes], scratch: Path,
) -> tuple[bytes, list[str], list[str]]:
    """The staged profile with the files the class rules cover added, and rule tests dropped.

    Returns ``(profile bytes, rule-added paths, rule-removed paths)``. A new tracked file the
    staged profile does not classify is added when a class rule admits it. A path the profile
    includes whose file is gone is dropped when the base ledger lists it under the rule (it has
    no path-specific record; a recorded test's removal withdraws its record, which only a
    maintainer can do). Whatever the result, the
    profile change from the base must be the rule's alone, or the refresh is refused.
    """
    staged = candidate_blobs[POLICY]
    document = verifier.strict_json(staged, code="CANDIDATE_POLICY_INVALID", label="staged profile")
    staged_policy = verifier._load_policy_bytes(staged, scratch, "staged.json", code="CANDIDATE_POLICY_INVALID")
    staged_includes = set(document.get("include_paths", []))
    includes = set(staged_includes)
    for path in sorted(set(candidate_blobs) - set(base_blobs)):
        if staged_policy.resolve(path).disposition == "unclassified" and \
                ledger_tool.rule_admits_new_file(path, candidate_blobs):
            includes.add(path)
    by_rule = ledger_tool.rule_entries(base_blobs)
    for path in sorted(includes):
        if path not in candidate_blobs and path in by_rule:
            includes.discard(path)
    profile = staged
    if includes != staged_includes:
        document["include_paths"] = sorted(includes)
        try:
            profile = ledger_tool.canonical_profile_bytes(document)
        except ValueError as error:
            raise RefreshRefused("CANDIDATE_POLICY_INVALID", POLICY, str(error)) from error
    base_profile = base_blobs.get(POLICY)
    if base_profile is None:
        raise RefreshRefused("BASE_POLICY_MISSING", POLICY, "the base carries no publication profile")
    if profile == base_profile:
        return profile, [], []
    split = verifier.rule_test_split(
        base_policy_bytes=base_profile, candidate_policy_bytes=profile,
        base_blobs=base_blobs, candidate_blobs=candidate_blobs,
        trusted_policy=verifier._load_policy_bytes(base_profile, scratch, "base.json", code="BASE_POLICY_INVALID"),
        candidate_policy=verifier._load_policy_bytes(profile, scratch, "candidate.json", code="CANDIDATE_POLICY_INVALID"),
    )
    if split.residual_policy_bytes is not None or not (split.added or split.removed):
        raise RefreshRefused(
            "POLICY_CHANGED", POLICY,
            "the publication profile changes beyond the files the class rules cover. That "
            "needs the externally blessed policy and policy-delta authority, which only a maintainer has; "
            "revert the profile or explain the change in the pull request",
        )
    return profile, list(split.added), list(split.removed)


def _generate(repo: Path, base: str | None) -> tuple[bytes, bytes, bytes, list[tuple[str, str]]]:
    """Return (profile bytes, ledger bytes, export bytes, claims) for the staged candidate.

    The ledger is written in its committed claims form (#1673), which carries no content
    hash, so an edit to an existing file alone leaves the ledger unchanged.
    A test file the test-file class rule covers is added to (or dropped from) the
    profile and the ledger. The fourth value names each changed path with its claim.
    """

    if _git(repo, "diff", "--quiet").returncode:
        raise RefreshRefused(
            "CANDIDATE_INDEX_STALE", "",
            "stage your changes first (git add), so the refresh reads the same index the "
            "publication audit does",
        )

    base_commit, tip = _resolve_base(repo, base)

    base_tree = verifier._rev_tree(repo, base_commit)
    base_blobs = verifier.read_tree(repo, base_tree)
    tree_result = _git(repo, "write-tree")
    candidate_tree = tree_result.stdout.strip()
    if tree_result.returncode or len(candidate_tree) != 40:
        raise RefreshRefused("CANDIDATE_TREE_INVALID", "", "cannot read the staged candidate tree")
    candidate_blobs = verifier.read_tree(repo, candidate_tree)
    if POLICY not in candidate_blobs:
        raise RefreshRefused("CANDIDATE_POLICY_MISSING", POLICY, "the staged tree carries no publication profile")

    with tempfile.TemporaryDirectory(prefix="contrib-refresh-rule-") as scratch:
        profile_bytes, rule_added, rule_removed = _rule_profile(base_blobs, candidate_blobs, Path(scratch))
    candidate_blobs = {**candidate_blobs, POLICY: profile_bytes}

    base_ledger = verifier.strict_json(
        base_blobs[LEDGER], code="BASE_LEDGER_INVALID", label="committed public ledger",
    )
    base_entries = verifier._entry_map(
        base_ledger, code="BASE_LEDGER_INVALID", label="committed public ledger",
    )

    changed = _changed_paths(base_blobs, candidate_blobs)
    kept: list[tuple[str, str]] = []
    for path in changed:
        if path in rule_added or path in rule_removed:
            continue
        if path not in base_blobs:
            reason = ledger_tool.rule_refusal_for_new_file(path, candidate_blobs)
            rule = ledger_tool.new_file_rule(path)
            raise RefreshRefused(
                "NEW_PUBLIC_PATH", path,
                f"this file has no committed public entry, so it cannot be refreshed, and the {rule} "
                f"class rule does not cover it ({reason}); say in the pull request what it is and where "
                "it came from, and a maintainer admits the path",
            )
        if path not in candidate_blobs:
            raise RefreshRefused(
                "REMOVED_PUBLIC_PATH", path,
                "this file left the tree; removing a public path other than a test file the test-file "
                "class rule covers is a maintainer decision, not a refresh",
            )
        entry = base_entries.get(path)
        if entry is None:
            raise RefreshRefused(
                "CHANGED_PATH_NOT_PUBLIC", path,
                "this changed path has no committed public entry, so its change is not describable",
            )
        if entry.get("classification") == "unresolved":
            raise RefreshRefused(
                "UNRESOLVED_ENTRY", path,
                "the committed public entry is unresolved and cannot be refreshed; a maintainer "
                "must record its provenance first",
            )

    # A base still on the hashed schema-1 ledger is validated in that form first, so a
    # malformed base is refused rather than silently converted.
    errors = ledger_tool.validate_ledger(base_ledger, require_hashes=True, require_resolved=True)
    new_ledger = ledger_tool.claims_ledger(base_ledger)
    branch = _claims(candidate_blobs[LEDGER]) if LEDGER in candidate_blobs else new_ledger
    main = new_ledger if tip == base_commit else _claims(verifier._git(repo, "show", f"{tip}:{LEDGER}"))
    changes = _merge_claims(new_ledger, branch, main)
    new_ledger["entries"] = [changes.get(row["path"], row) for row in new_ledger["entries"]]
    for path in changed:
        if path not in changes and path not in rule_added and path not in rule_removed:
            kept.append((path, str(base_entries[path].get("classification"))))
    if rule_added or rule_removed:
        # The entry the hosted attestation generates for a new path with no exact record: the
        # class and evidence the gate's classifier gives it.
        entries = [entry for entry in new_ledger["entries"] if entry["path"] not in set(rule_removed)]
        for path in rule_added:
            classification, evidence = ledger_tool._class_for(path, None, candidate_blobs)
            entries.append({"path": path, "classification": classification, "evidence": evidence})
            rule = ledger_tool.new_file_rule(path)
            kept.append((path, f"{classification}, new under the {rule} class rule"))
        kept.extend((path, "dropped under the test-file class rule") for path in rule_removed)
        new_ledger["entries"] = sorted(entries, key=lambda entry: entry["path"])
    errors += ledger_tool.validate_ledger(new_ledger, require_resolved=True)
    if errors:
        raise RefreshRefused("GENERATED_LEDGER_INVALID", "", errors[0])
    ledger_bytes = ledger_tool._canonical_json_bytes(new_ledger)

    with tempfile.TemporaryDirectory(prefix="contrib-refresh-policy-") as scratch:
        policy = verifier._load_policy_bytes(
            candidate_blobs[POLICY], Path(scratch), "policy.json", code="CANDIDATE_POLICY_INVALID",
        )
        export_document = verifier._generate_ephemeral_export(
            candidate_blobs=candidate_blobs,
            candidate_policy=policy,
            ledger_bytes=ledger_bytes,
        )
    export_bytes = ledger_tool._canonical_json_bytes(
        public_export.build_control_document(export_document)
    )
    return profile_bytes, ledger_bytes, export_bytes, kept


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__.splitlines()[0],
        epilog="A refusal prints a code and the reason: read the reason first. GENERATED_LEDGER_INVALID can also "
               "mean that the ledger the branch started from is damaged, which the maintainer repairs. The codes: "
               "CONTRIBUTING.md, Provenance controls. Exit codes: 0 refreshed (or --check reported), 1 refused, "
               "2 the verifier rejected an input, 3 the refreshed files could not be staged.")
    parser.add_argument("--repo", type=Path, default=ROOT,
                        help="repository to refresh (default: the repository this tool lives in)")
    parser.add_argument("--base", default=None,
                        help="base tip for claim changes (default: origin/main)")
    parser.add_argument("--check", action="store_true",
                        help="report what would change; write nothing")
    args = parser.parse_args(sys.argv[1:] if argv is None else argv)

    repo = args.repo.resolve()
    try:
        profile_bytes, ledger_bytes, export_bytes, kept = _generate(repo, args.base)
    except RefreshRefused as error:
        print("contrib-refresh: REFUSED", file=sys.stderr)
        print(f"  {error.code}: {error.path or '<repository>'}: {error.detail}", file=sys.stderr)
        return 1
    except verifier.VerifyError as error:
        print(f"contrib-refresh: {error.code}: {error}", file=sys.stderr)
        return 2

    for path, classification in kept:
        print(f"claim kept {path} ({classification})")
    changes = [
        name for name, raw in ((POLICY, profile_bytes), (LEDGER, ledger_bytes), (EXPORT, export_bytes))
        if not (repo / name).is_file() or (repo / name).read_bytes() != raw
    ]

    if args.check:
        print(f"contrib-refresh: {len(kept)} changed path(s) keep their claims; "
              f"{', '.join(changes) or 'no control'} would change; wrote nothing (--check)")
        return 0

    ledger_target = repo / LEDGER
    export_target = repo / EXPORT
    ledger_target.parent.mkdir(parents=True, exist_ok=True)
    if (repo / POLICY).read_bytes() != profile_bytes:
        (repo / POLICY).write_bytes(profile_bytes)
    ledger_target.write_bytes(ledger_bytes)
    export_target.write_bytes(export_bytes)
    staged = _git(repo, "add", "--", POLICY, LEDGER, EXPORT)
    if staged.returncode:
        print("contrib-refresh: GIT_ERROR: could not stage the refreshed controls", file=sys.stderr)
        return 3
    print(f"contrib-refresh: OK ({len(kept)} changed path(s) keep their claims; "
          f"{', '.join(changes) or 'no control'} changed; controls staged)")
    print("  the maintainer's trusted attestation re-derives these files at landing")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
