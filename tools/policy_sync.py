#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Report, and optionally apply, drift between tracked paths and the canonical policy.

``--check`` (the default) reports any tracked path the canonical policy does not
classify and exits non-zero. It changes nothing and is safe for CI and hooks.

``--apply`` adds the drifted paths to ``include_paths``. That is a convenience for
routine, obviously-safe additions **only**; it deliberately refuses to add anything
matching a high-risk pattern (fonts, binary/asset extensions, PGF/PGD/key-adjacent
names). Those must be hand-edited by a human who has made an actual publication
decision, with a rationale, and they show up in the review diff either way.

The friction is the point. Adding a file to the public surface is a publication
decision. It was the absence of any such moment -- new paths under ``src/`` and
``tools/`` being assumed publishable -- that produced the 2026-08-11 breach.

``--admission-pending-base REF`` (the local commit and push hooks) reports an
unclassified path that the admission base does not carry, and whose name
is not high-risk, as awaiting the maintainer's admission, and passes when every
unclassified path is such a one (rules relief, owner decision 2026-12-01). A
hosted run (``GITHUB_ACTIONS=true``) ignores the option, so the hosted hygiene
job and the Trusted provenance attestation still fail until the admission.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
from publication_policy import UNCLASSIFIED, load_policy  # noqa: E402

DEFAULT_POLICY = ROOT / "assets" / "public_source_profile.json"

#: Paths that --apply will never add on its own authority. These are the classes
#: where "is this publishable?" is a real question rather than a formality.
HIGH_RISK = (
    re.compile(r"(?:^|/)font/", re.IGNORECASE),
    re.compile(r"\.(?:pgf|ttf|otf|bin|dat|prx|elf|iso|cso|pbp|psar|sfo|gim|vag|pmf|at3)$", re.IGNORECASE),
    re.compile(r"pg[df]", re.IGNORECASE),
    re.compile(r"(?:key|vkey|kirk|amctrl|secret|token)", re.IGNORECASE),
    re.compile(r"(?:oracle|memstick|original_game|place_game_here)", re.IGNORECASE),
)


def tracked_paths(repo_root: Path) -> list[str]:
    """Every path in the index, exactly as Git names it.

    ``-z`` keeps a name with spaces whole and stops Git quoting a non-ASCII
    one. A tracked path missing from disk is still tracked, so it is classified
    like any other rather than dropped from the check.
    """
    out = subprocess.run(["git", "ls-files", "-z"], cwd=repo_root, capture_output=True, check=True)
    return [
        item.decode("utf-8", errors="surrogateescape")
        for item in out.stdout.split(b"\0")
        if item
    ]


def is_high_risk(path: str) -> bool:
    return any(pattern.search(path) for pattern in HIGH_RISK)


def hosted_runner() -> bool:
    """True on a hosted CI runner, where ``--admission-pending-base`` is ignored and every finding stays fatal.

    GitHub Actions sets ``GITHUB_ACTIONS=true`` in every job. The hosted hygiene job runs the same pre-commit
    hooks as a local commit, so the relief has to switch itself off there rather than rely on the hook entry.
    """
    return os.environ.get("GITHUB_ACTIONS", "").strip().lower() == "true"


def admission_base(repo_root: Path, ref: str, *, env: dict[str, str] | None = None) -> str | None:
    """Use the incoming commit during a merge from ref, otherwise the usual merge base."""
    def git(*args: str) -> subprocess.CompletedProcess[bytes]:
        return subprocess.run(["git", *args], cwd=repo_root, env=env, capture_output=True, check=False)

    if not ref.strip() or ref.startswith("-"):
        return None
    base = git("merge-base", "HEAD", ref)
    sha = base.stdout.decode("ascii", errors="replace").strip()
    if base.returncode != 0 or not sha:
        return None

    # rev-parse MERGE_HEAD can return only the first head of an octopus merge.
    path = git("rev-parse", "--git-path", "MERGE_HEAD")
    if path.returncode != 0:
        return sha
    try:
        heads = (repo_root / os.fsdecode(path.stdout.rstrip(b"\n"))).read_bytes().splitlines()
    except OSError:
        return sha
    if len(heads) != 1 or len(heads[0]) != len(sha) or not re.fullmatch(rb"[0-9a-f]+", heads[0]):
        return sha
    incoming = heads[0].decode("ascii")
    return incoming if git("merge-base", "--is-ancestor", incoming, ref).returncode == 0 else sha


def base_paths(repo_root: Path, ref: str) -> frozenset[str] | None:
    """Every path of the admission base, or ``None`` when that base cannot be read."""
    sha = admission_base(repo_root, ref)
    if sha is None:
        return None
    listing = subprocess.run(["git", "ls-tree", "-r", "-z", "--full-tree", "--name-only", f"{sha}^{{tree}}"],
                             cwd=repo_root, capture_output=True, check=False)
    if listing.returncode != 0:
        return None
    return frozenset(item.decode("utf-8", errors="surrogateescape") for item in listing.stdout.split(b"\0") if item)


def _regen_export(policy) -> None:
    """Regenerate the committed export control from the current policy.

    ``PUBLIC_EXPORT.json`` is evidence derived from the policy, never a second
    place where publication decisions live. It is regenerated, not edited.
    """
    import public_export

    export_path = ROOT / "PUBLIC_EXPORT.json"
    files = public_export.index_files(ROOT)
    ledger_path = ROOT / "assets" / "public_provenance_ledger.json"
    manifest_path = ROOT / "assets" / "release_manifest.json"
    document = public_export.build_document(
        policy,
        files,
        provenance_ledger=ledger_path.read_bytes() if ledger_path.is_file() else None,
        manifest=manifest_path.read_bytes() if manifest_path.is_file() else None,
    )
    # The committed control carries the policy-decided fields only.  The
    # tree-wide digests and counts, and the policy digest itself, are recomputed
    # by the publication audit and the trusted attestation at verification time;
    # committing them would make every unrelated merge, and every admitted path,
    # rewrite the same line and conflict with every open pull request.
    public_export.write_control_document(export_path, document)
    print(f"regenerated {export_path.name} for policy digest {policy.digest[:16]}...")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--policy", type=Path, default=DEFAULT_POLICY)
    parser.add_argument("--apply", action="store_true",
                        help="add low-risk drifted paths to include_paths (high-risk paths are refused)")
    parser.add_argument("--regen-export", action="store_true",
                        help="regenerate the committed PUBLIC_EXPORT.json control from the current policy")
    parser.add_argument("--admission-pending-base", metavar="REF", default=None,
                        help="local hooks: an unclassified path absent from the admission base with a name "
                             "that is not high-risk awaits admission and does not fail the check; "
                             "ignored on a hosted runner (GITHUB_ACTIONS=true)")
    args = parser.parse_args(argv)

    policy = load_policy(args.policy)

    if args.regen_export:
        _regen_export(policy)
    drift = [p for p in tracked_paths(ROOT) if policy.resolve(p).disposition == UNCLASSIFIED]

    if not drift:
        print(f"policy sync: OK (no unclassified tracked paths; policy digest {policy.digest[:16]}...)")
        return 0

    risky = [p for p in drift if is_high_risk(p)]
    routine = [p for p in drift if not is_high_risk(p)]

    print(f"policy sync: {len(drift)} tracked path(s) are not classified by {args.policy}")
    for path in routine:
        print(f"  unclassified: {path}")
    for path in risky:
        print(f"  unclassified (HIGH RISK - hand-edit required): {path}")

    if not args.apply and args.admission_pending_base is not None:
        hosted = hosted_runner()
        carried = None if hosted else base_paths(ROOT, args.admission_pending_base)
        if hosted:
            print("\n--admission-pending-base is ignored on a hosted runner (GITHUB_ACTIONS=true); every "
                  "unclassified path stays a failure", file=sys.stderr)
        elif carried is None:
            print(f"\nno admission-pending base (merge-base of HEAD and {args.admission_pending_base!r} "
                  "cannot be read); every unclassified path stays a failure", file=sys.stderr)
        elif all(path not in carried for path in routine) and not risky:
            for path in routine:
                print(f"ADMISSION_PENDING (warning): {path}: new on this branch and not admitted yet; the push may "
                      "go ahead, and the pull request's Trusted provenance attestation stays red until the "
                      "maintainer admits it")
            return 0

    if not args.apply:
        print("\nAdd each path to include_paths as a reviewed publication decision, "
              "or to exclude_paths with a rationale. Re-run with --apply to add the "
              "routine ones automatically.", file=sys.stderr)
        return 1

    if risky:
        print(f"\nrefusing --apply: {len(risky)} high-risk path(s) require a human publication "
              f"decision and an explicit exclude_rationale entry if excluded", file=sys.stderr)
        return 1

    document = json.loads(args.policy.read_text(encoding="utf-8"))
    document["include_paths"] = sorted(set(document["include_paths"]) | set(routine))
    with args.policy.open("w", encoding="utf-8", newline="\n") as stream:
        stream.write(json.dumps(document, indent=2, ensure_ascii=False) + "\n")

    updated = load_policy(args.policy)
    print(f"\nadded {len(routine)} path(s); policy digest {policy.digest[:16]}... -> {updated.digest[:16]}...")
    print("Regenerate PUBLIC_EXPORT.json (--regen-export), then re-audit.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
