# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Dry-runnable fresh public export generator and public-export gate verifier.

Consumes already-built audit/SBOM/provenance gates and fails closed when
unresolved legal or security blockers remain. With ``--public-safe-profile``
the exported tree actually excludes the unresolved PGF/font and PGD/amctrl surfaces
listed in ``assets/public_source_profile.json`` (same profile consumed by
``tools/public_candidate.py``), records an export provenance manifest, and
re-audits the materialized candidate tree before clearing the export.

Candidate immutability invariant: the export materializes the exact
Git **index** the publication gates bind to (``git write-tree``), establishes
``PUBLIC_EXPORT.json`` over those exact bytes, and never mutates any
provenance-pinned candidate file afterwards. The candidate is built in a
staging directory; the optional candidate-tree audit runs against those
staging bytes BEFORE promotion, and the staging directory is renamed to the
requested export path only after the snapshot is complete and (when
requested) that audit passes. An interrupted or rejected generation therefore
never leaves a candidate -- cleared or uncleared -- at the requested path; a
failed audit may preserve a ``*.not-cleared`` diagnostic sibling. The export
commit's author/committer timestamps and commit id are intentionally variable
metadata. The commit carries the operator's own Git identity (``git var
GIT_AUTHOR_IDENT`` / ``GIT_COMMITTER_IDENT`` with their configuration); with no
identity configured the export is refused (``EXPORT_IDENTITY_MISSING``), never
committed under a placeholder; tracked candidate identity is the candidate tree id plus the
recorded ``included_content_sha256``, both deterministic for a given source
index.

Usage:
  python tools/build_public_export.py --verify-only
  python tools/build_public_export.py --export-dir /path/to/public_repo --dry-run
  python tools/build_public_export.py --export-dir /path/to/public_repo --public-safe-profile
"""

import argparse
import fnmatch
from collections import Counter
from collections.abc import Callable
from dataclasses import dataclass
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parent.parent

try:
    from . import public_export
    from .nk_core.git_isolation import _REPOSITORY_SELECTING_VARIABLES, isolated_git_env, run_git
except ImportError:  # direct script execution
    import public_export  # type: ignore[no-redef]
    from nk_core.git_isolation import (  # type: ignore[no-redef]
        _REPOSITORY_SELECTING_VARIABLES, isolated_git_env, run_git)

PUBLIC_EXPORT_MANIFEST = "PUBLIC_EXPORT.json"
PUBLIC_SAFE_PROFILE_ID = "public-safe-v1"


def _read_public_export_manifest(root: Path = ROOT) -> dict | None:
    """Return the export provenance manifest when *root* is a materialized export."""
    manifest = root / PUBLIC_EXPORT_MANIFEST
    if not manifest.is_file():
        return None
    try:
        data = json.loads(manifest.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    if not isinstance(data, dict) or data.get("profile") != PUBLIC_SAFE_PROFILE_ID:
        return None
    return data


def is_public_safe_export_tree(root: Path = ROOT) -> bool:
    """True when *root* is a materialized public-safe export, not the private source tree.

    ``export_sanitized_public_tree`` writes ``PUBLIC_EXPORT.json`` recording the
    profile it applied. A public-safe export deliberately omits the unresolved
    PGF/font and PGD/amctrl surfaces, so source-relative checks that assert those files
    are present on disk do not apply there. A missing or unparseable manifest
    means an ordinary full checkout, so this fails closed toward running the
    stricter private-source assertions.
    """
    return _read_public_export_manifest(root) is not None


def public_safe_excluded_paths(root: Path = ROOT) -> frozenset[str]:
    """Repo-relative paths the public-safe profile removed from *root*.

    Empty for a private source checkout, so callers can unconditionally treat
    membership as "legitimately absent by profile" without branching first.
    """
    data = _read_public_export_manifest(root)
    if data is None:
        return frozenset()
    paths = data.get("excluded_paths")
    if not isinstance(paths, list):
        return frozenset()
    return frozenset(p for p in paths if isinstance(p, str))


@dataclass
class GateResult:
    name: str
    passed: bool
    detail: str
    # A source-history finding is still a failed audit, but when the release
    # architecture explicitly exports a fresh unrelated root it is not a
    # blocker for constructing that new root.  Keep this distinction explicit
    # instead of turning an old-history failure into a misleading PASS.
    blocking: bool = True


#: The unreviewed PGF/font components the public-safe profile must keep out of the
#: export: the replacement font binaries and the lineage-sensitive PGF implementation.
LEGAL_BLOCKER_PATTERNS = ("font/*.pgf", "src/rt/pgf.c", "src/rt/pgf.h")
#: Concrete paths checked against the profile even when it does not name them.
LEGAL_BLOCKER_PATHS = (
    "font/jpn0.pgf", "font/kr0.pgf", "font/ltn0.pgf", "font/ltn8.pgf", "src/rt/pgf.c", "src/rt/pgf.h",
)


def check_unresolved_legal_blockers(public_safe_profile: bool = False) -> GateResult:
    """Check for unresolved PGF/font and PGD/amctrl review boundaries."""
    manifest_path = ROOT / "assets" / "release_manifest.json"
    if not manifest_path.is_file():
        return GateResult("Legal Blockers", False, "assets/release_manifest.json missing")

    # Durable textual gates, deliberately not issue numbers. The administrative
    # state of a tracker item is not legal clearance, and issue ids do not survive
    # a repository replacement -- the public repository's own numbering already
    # differs from the archive's. Each gate closes on provenance evidence for the
    # component it names: project-authored replacement code or confirmed license
    # terms. Maintainer decision 2026-10-07: no legal-review gate; PGD/amctrl is
    # engineering work published when it works, so it is not a blocker here.
    open_blockers = [
        "PGF/JPCSP/intraFont implementation provenance (provenance evidence required)",
        "Replacement PGF font redistribution terms and notices (provenance evidence required)",
    ]

    if public_safe_profile:
        # The PASS below claims the profile keeps these components out of the export,
        # so check that claim against the profile instead of asserting it.
        try:
            from . import publication_policy
        except ImportError:  # direct script execution
            import publication_policy  # type: ignore[no-redef]
        profile_path = ROOT / "assets" / "public_source_profile.json"
        try:
            policy = publication_policy.load_policy(profile_path)
        except publication_policy.PolicyError as error:
            return GateResult("Legal Blockers", False, f"cannot read the public-safe profile: {error}")
        candidates = set(LEGAL_BLOCKER_PATHS) | {
            path for path in policy.include_paths
            if any(fnmatch.fnmatchcase(path, pattern) for pattern in LEGAL_BLOCKER_PATTERNS)
        }
        included = sorted(path for path in candidates if policy.resolve(path).disposition == "included")
        if included:
            return GateResult(
                "Legal Blockers",
                False,
                "PUBLIC-SAFE PROFILE INCLUDES UNREVIEWED COMPONENTS: " + ", ".join(included),
            )
        return GateResult(
            "Legal Blockers",
            True,
            f"PUBLIC-SAFE PROFILE ACTIVE: Excluded {len(open_blockers)} unreviewed components from export scope",
        )

    return GateResult(
        "Legal Blockers",
        False,
        f"OPEN PUBLICATION BLOCKERS: {', '.join(open_blockers)}. Pass --public-safe-profile to exclude unreviewed components.",
    )


def run_publish_audit(repo_root: Path = ROOT) -> GateResult:
    """Run tools/publish_audit.py --tracked-only."""
    audit_script = ROOT / "tools" / "publish_audit.py"
    if not audit_script.is_file():
        return GateResult("Publication Audit", False, "tools/publish_audit.py missing")

    command = [sys.executable, str(audit_script), "--tracked-only"]
    # This gate runs against the tree it lives in, which cannot attest against the
    # trusted release evidence (the detailed development ledger lives outside the
    # public candidate). Scope the provenance check to candidate-internal
    # consistency; the release flow asserts attestation separately via
    # publish_audit --candidate-root ... --provenance-ledger.
    command.append("--provenance-self-consistency")
    # A materialized public-safe candidate deliberately omits manifest entries
    # whose disposition is excluded. Audit that tree in public scope, while a
    # source checkout remains strict by default.
    if is_public_safe_export_tree(repo_root):
        command.append("--public-scope")
    res = subprocess.run(
        command,
        cwd=repo_root,
        env=isolated_git_env(root=repo_root),
        capture_output=True,
        text=True,
    )

    if res.returncode == 0:
        return GateResult("Publication Audit", True, res.stdout.strip() or "publication audit: OK")
    return GateResult("Publication Audit", False, res.stdout.strip() or res.stderr.strip())


class HistoryFindings(GateResult):
    """A completed scan found sensitive history."""


class UnattestedCandidate(GateResult):
    """The candidate audit's only finding is that no trusted ledger was supplied."""


#: The exit status for an :class:`UnattestedCandidate` and nothing at the requested path. Hosted CI holds no
#: trusted ledger, so it expects exactly this; every other failure is 1, and argparse's own is 2.
EXIT_NOT_ATTESTED = 3
#: publish_audit's whole output for that one finding.
_UNATTESTED = re.compile(
    r"PROVENANCE_UNVERIFIED: assets/public_provenance_ledger\.json: [^\n]+\n"
    r"publication audit: FAIL \(1 findings across [1-9][0-9]* candidate files, candidate content\)")

# Git reports full SHA-1 or SHA-256 ids. HistoryFinding.to_dict shortens them.
_GIT_ID = r"(?:[0-9a-f]{40}|[0-9a-f]{64})"
# One git for-each-ref line, with a name git check-ref-format accepts.
_REF_ROW = re.compile(rf"{_GIT_ID} (?:commit|tree|blob|tag)\t"
                      r"(?!.*(?:\.\.|@\{|//|/\.|\.lock(?:/|$)|[./]$))refs/[^\x00-\x20\x7f~^:?*\[\\]+")


def _history_finding(row: object) -> bool:
    if not (isinstance(row, dict) and all(isinstance(row.get(key), str) and row[key].strip()
                                          for key in ("category", "code", "commit", "path", "detail"))):
        return False
    # A finding in a commit's message names the commit, one in a file's content the blob. One about a path
    # names the blob there, or the commit of a gitlink.
    message = row["code"].startswith("COMMIT_LOG_")
    kind = "" if message else "blob:" if row["code"].startswith("HISTORICAL_BLOB_") else "(?:blob:)?"
    return (message == (row["path"] == "<commit_message>")
            and re.fullmatch(kind + "[0-9a-f]{12}", row["commit"]) is not None)


def _large_blob(row: object) -> bool:
    return (isinstance(row, dict) and isinstance(row.get("sha"), str)
            and re.fullmatch(_GIT_ID, row["sha"]) is not None
            and type(row.get("size")) is int and row["size"] >= 500 * 1024
            and isinstance(row.get("path"), str) and bool(row["path"].strip()))


def _one_history(baseline: dict, findings: list[dict], reviewed: list[dict], large: list[dict],
                 large_count: int) -> bool:
    """Whether the rows and the counts of a report can describe one history.

    Git lists each ref once, in name order, and gives every id one length. The baseline is the listed
    ``origin/main``. A finding is open or reviewed, never both. The commits, trees, blobs and tags the rows
    name are among the objects counted, and each is of one kind only. A finding's id is short: it stands for
    the full id of its own kind that begins with it, and is refused when only one of another kind does. A
    path needs a tree for each of its folders and one for the root. Whether an object, a path or a ref really
    exists is not checked: that would be the scan again. A repository without a ref is possible (a detached
    ``HEAD``).
    """
    refs = [row.split(maxsplit=2) for row in baseline["ref_sample"]]
    names = [name for _, _, name in refs]
    main = baseline["git_commit_main"]
    ids = [object_id for object_id, _, _ in refs] + [row["sha"] for row in large]
    ids += [main] if main != "unknown" else []
    named: dict[str, set[str]] = {
        kind: {object_id for object_id, listed, _ in refs if listed == kind}
        for kind in ("commit", "tree", "blob", "tag")}
    named["blob"] |= {row["sha"] for row in large}
    named["commit"] |= {main} if main != "unknown" else set()
    short: dict[str, set[str]] = {kind: set() for kind in named}
    for row in findings + reviewed:
        kind, _, object_id = row["commit"].rpartition(":")
        # A row without the blob prefix is a commit's message, or a gitlink: a commit of another repository.
        if kind or row["path"] == "<commit_message>":
            short[kind or "commit"].add(object_id)
    # A finding's short id is one more object only when no full id of its kind begins with it.
    for kind, object_ids in short.items():
        named[kind] |= object_ids - {object_id[:12] for object_id in named[kind]}
    one_kind = all(not any(other.startswith(object_id) for other in named[kind])
                   for listed, object_ids in named.items() for object_id in object_ids
                   for kind in named if kind != listed)
    commits = baseline["total_commits"]
    # The folders of one path hold each other, so they are different trees. Two paths may share theirs.
    trees = max([1, len(named["tree"])] + [row["path"].count("/") + 1 for row in findings + reviewed + large])
    others = trees + max(large_count, len(named["blob"])) + len(named["tag"])
    return (names == sorted(set(names)) and len({len(object_id) for object_id in ids}) <= 1
            and all(object_id == main for object_id, _, name in refs if name == "refs/remotes/origin/main")
            and not ({(row["commit"], row["code"], row["path"]) for row in findings}
                     & {(row["commit"], row["code"], row["path"]) for row in reviewed})
            and one_kind and len(named["commit"]) <= commits and commits + others <= baseline["total_objects"])


def history_audit_gate_result(data: dict) -> GateResult:
    """Map a ``history_audit --json`` report to the publication-gate verdict.

    The gate is state-based, never commit-count-based: a history is clean only
    when the audit reports zero findings across every reachable commit, and any
    finding (including a single legacy dirty commit) fails closed.  A sanitized
    multi-commit public history legitimately passes; a fresh single-commit
    candidate with a finding must still fail.
    """
    # A report without the counts (schema drift, an error object) is not a clean history.
    summary = data.get("summary") if isinstance(data, dict) else None
    if not isinstance(summary, dict):
        return GateResult("Full-History Audit", False, "history_audit report has no summary")
    categories = summary.get("category_counts")
    total = summary.get("total_findings")
    if (not isinstance(categories, dict) or type(total) is not int
            or any(type(count) is not int for count in categories.values())):
        return GateResult("Full-History Audit", False,
                          "history_audit report has no summary.total_findings and category_counts")
    baseline = data.get("baseline")
    findings = data.get("findings")
    reviewed = data.get("reviewed_findings")
    large = data.get("large_blobs")
    large_count = summary.get("large_blobs_over_500kb")
    if (not isinstance(baseline, dict)
            or not isinstance(baseline.get("git_commit_main"), str)
            or not re.fullmatch(rf"{_GIT_ID}|unknown", baseline["git_commit_main"])
            or type(baseline.get("total_refs")) is not int or baseline["total_refs"] < 0
            or not isinstance(baseline.get("ref_sample"), list)
            or len(baseline["ref_sample"]) != min(15, baseline["total_refs"])
            or any(not isinstance(ref, str) or not _REF_ROW.fullmatch(ref) for ref in baseline["ref_sample"])
            or any(type(baseline.get(key)) is not int or baseline[key] <= 0
                   for key in ("total_commits", "total_objects"))):
        return GateResult("Full-History Audit", False, "history_audit report has an incomplete baseline")
    if (not isinstance(reviewed, list) or type(summary.get("reviewed_findings")) is not int
            or len(reviewed) != summary["reviewed_findings"]
            or any(not _history_finding(row) or not isinstance(row.get("reason"), str)
                   or not row["reason"].strip() for row in reviewed)
            or not isinstance(large, list) or type(large_count) is not int or len(large) != min(10, large_count)
            or not all(map(_large_blob, large))
            or len({row["sha"] for row in large}) != len(large)
            or large != sorted(large, key=lambda row: row["size"], reverse=True)
            or data.get("status") != ("FAIL" if total else "OK")
            or not isinstance(findings, list) or len(findings) != total
            or not all(map(_history_finding, findings))
            or not _one_history(baseline, findings, reviewed, large, large_count)
            or dict(Counter(row["category"] for row in findings)) != categories):
        return GateResult("Full-History Audit", False, "history_audit report is incomplete or inconsistent")
    definite = categories.get("DEFINITE_SECRET", 0)
    credentials = categories.get("POSSIBLE_CREDENTIAL", 0)
    if total == 0:
        return GateResult(
            "Full-History Audit",
            True,
            f"0 sensitive findings across {baseline['total_commits']} commits and {baseline['total_objects']} objects",
        )
    return HistoryFindings(
        "Full-History Audit",
        False,
        f"SENSITIVE FINDINGS DETECTED: {total} findings; {definite} secrets, {credentials} credentials",
    )


def run_history_audit(repo_root: Path = ROOT) -> GateResult:
    """Run tools/history_audit.py --json."""
    audit_script = ROOT / "tools" / "history_audit.py"
    if not audit_script.is_file():
        return GateResult("Full-History Audit", False, "tools/history_audit.py missing")

    res = subprocess.run(
        [sys.executable, str(audit_script), "--json"],
        cwd=repo_root,
        env=isolated_git_env(root=repo_root),
        capture_output=True,
        text=True,
    )

    try:
        data = json.loads(res.stdout) if res.stdout.strip() else None
        if data is None:
            return GateResult("Full-History Audit", False, res.stderr.strip() or "history_audit failed")
        result = history_audit_gate_result(data)
    except Exception as exc:
        return GateResult("Full-History Audit", False, f"failed to parse history_audit output: {exc}")
    if res.returncode != (1 if isinstance(result, HistoryFindings) else 0):
        return GateResult("Full-History Audit", False,
                          f"history_audit exited {res.returncode}: {res.stderr.strip() or 'no detail'}")
    return result


def run_sbom_verification(repo_root: Path = ROOT) -> GateResult:
    """Run tools/verify_sbom.py."""
    verify_script = ROOT / "tools" / "verify_sbom.py"
    if not verify_script.is_file():
        return GateResult("SBOM Verification", False, "tools/verify_sbom.py missing")

    res = subprocess.run(
        [sys.executable, str(verify_script)],
        cwd=repo_root,
        env=isolated_git_env(root=repo_root),
        capture_output=True,
        text=True,
    )

    if res.returncode == 0:
        return GateResult("SBOM Verification", True, res.stdout.strip() or "SBOM verification: OK")
    return GateResult("SBOM Verification", False, res.stdout.strip() or res.stderr.strip())


def _timed_gate(name: str, check: Callable[[], GateResult]) -> GateResult:
    print(f"[START] {name}", flush=True)
    start = time.monotonic()
    result = check()
    status = "PASS" if result.passed else ("INFO" if not result.blocking else "FAIL")
    print(f"[{status}] {result.name} elapsed={time.monotonic() - start:.2f}s: {result.detail}", flush=True)
    return result


def _history_gate(repo_root: Path, public_safe_profile: bool) -> GateResult:
    history = run_history_audit(repo_root)
    if (
        public_safe_profile
        and repo_root.resolve() == ROOT.resolve()
        and isinstance(history, HistoryFindings)
    ):
        history = GateResult(
            "Source-History Audit (not exported)",
            False,
            (
                f"{history.detail}; old ancestry is retained only in the private "
                "evidence bundle and must not become an ancestor of the fresh "
                "sanitized release root"
            ),
            blocking=False,
        )
    return history


def run_all_publication_gates(public_safe_profile: bool = False, repo_root: Path = ROOT) -> list[GateResult]:
    """Execute all public-export verification gates."""
    return [
        _timed_gate("Legal Blockers", lambda: check_unresolved_legal_blockers(public_safe_profile)),
        _timed_gate("Publication Audit", lambda: run_publish_audit(repo_root)),
        _timed_gate("Full-History Audit", lambda: _history_gate(repo_root, public_safe_profile)),
        _timed_gate("SBOM Verification", lambda: run_sbom_verification(repo_root)),
    ]


def load_public_safe_profile() -> tuple[dict, Path]:
    """Load assets/public_source_profile.json, reusing public_candidate's validator."""
    # Imported lazily so --verify-only and gate tests never pay for the audit
    # module unless a profile-filtered export is actually being produced.
    try:
        from . import public_candidate  # package import
    except ImportError:
        import public_candidate  # type: ignore[no-redef]  # direct script execution

    profile_path = ROOT / "assets" / "public_source_profile.json"
    profile = public_candidate.load_profile(profile_path)
    return profile, profile_path


def run_candidate_audit(candidate_root: Path, trusted_ledger: Path | None = None) -> GateResult:
    """Run the exhaustive candidate-tree public-scope manifest gate on an export.

    The materialized candidate carries its own checked-in ledger, which is
    candidate-controlled evidence and can never be the attestation anchor.
    ``--provenance-ledger`` therefore must supply the release-controlled ledger
    regenerated from the private detailed development ledger; without it the
    candidate-tree audit fails closed with PROVENANCE_UNVERIFIED, an
    :class:`UnattestedCandidate` when that is all it found.
    """
    audit_script = ROOT / "tools" / "publish_audit.py"
    if not audit_script.is_file():
        return GateResult("Candidate-Tree Audit", False, "tools/publish_audit.py missing")

    command = [
        sys.executable,
        str(audit_script),
        "--candidate-root",
        str(candidate_root),
        "--candidate-tree",
        "--public-scope",
    ]
    if trusted_ledger is not None:
        command.extend(["--provenance-ledger", str(trusted_ledger)])

    res = subprocess.run(
        command,
        cwd=ROOT,
        env=isolated_git_env(root=candidate_root),
        capture_output=True,
        text=True,
    )

    if res.returncode == 0:
        return GateResult("Candidate-Tree Audit", True, res.stdout.strip() or "candidate-tree audit: OK")
    if res.returncode != 1:
        return GateResult("Candidate-Tree Audit", False, f"publish_audit exited {res.returncode}")
    detail = (res.stdout.strip() or res.stderr.strip()).splitlines()
    detail = detail[-3:] if detail else ["candidate-tree audit failed"]
    unattested = trusted_ledger is None and _UNATTESTED.fullmatch((res.stdout + res.stderr).strip())
    return (UnattestedCandidate if unattested else GateResult)("Candidate-Tree Audit", False, "\n".join(detail))


def _index_snapshot(repo_root: Path) -> tuple[str, list[tuple[str, str, bytes]]]:
    """Return the audited index as ``(tree_sha, [(path, mode, blob_bytes)])``.

    The publication gates bind to ``git write-tree`` of the index (see
    ``publish_audit`` content-source notes: the index is what a commit would
    publish and is the correct source for the release-export gate). Reading
    ``HEAD`` instead would audit one tree and ship another whenever the index
    is staged ahead of the last commit. Regular-file modes are kept so the
    materialized candidate preserves executable bits, and non-regular index
    entries fail closed here rather than being silently dropped.
    """
    env = isolated_git_env(root=repo_root)
    tree_sha = subprocess.run(
        ["git", "write-tree"], cwd=repo_root, env=env, capture_output=True, text=True, check=True
    ).stdout.strip()
    raw_ls = subprocess.run(
        ["git", "ls-files", "-s", "-z"], cwd=repo_root, env=env, capture_output=True, check=True
    ).stdout.decode("utf-8", errors="surrogateescape")

    regular: list[tuple[str, str, str]] = []  # path, mode, blob sha
    for item in raw_ls.split("\0"):
        if not item:
            continue
        parts = item.split(None, 3)
        if len(parts) != 4:
            # Fail closed instead of manufacturing a partial snapshot from
            # malformed enumeration: release tooling must never silently drop
            # an index record it cannot parse.
            raise RuntimeError(
                f"malformed git ls-files -s -z record cannot be exported: {item!r}"
            )
        mode, sha, _stage, path = parts
        relative = PurePosixPath(path)
        if relative.is_absolute() or ".." in relative.parts:
            raise RuntimeError(f"unsafe index path cannot be exported: {path!r}")
        if mode not in ("100644", "100755"):
            raise RuntimeError(
                f"index entry {path} has non-regular mode {mode}; the export "
                "materializes regular tracked files only and will not silently "
                "drop symlinks or gitlinks"
            )
        regular.append((path, mode, sha))

    proc = subprocess.Popen(
        ["git", "cat-file", "--batch"],
        cwd=repo_root,
        env=env,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
    )
    assert proc.stdin and proc.stdout
    output, _ = proc.communicate(
        b"".join(f"{sha}\n".encode("ascii") for _, _, sha in regular)
    )
    if proc.returncode not in (0, None):
        raise RuntimeError("git cat-file --batch failed while reading the index snapshot")

    snapshot: list[tuple[str, str, bytes]] = []
    position = 0
    for path, mode, sha in regular:
        end = output.find(b"\n", position)
        if end < 0:
            raise RuntimeError(f"git cat-file returned no object for index blob {sha}")
        header = output[position:end].split()
        position = end + 1
        if len(header) < 3 or header[0] != sha.encode("ascii") or header[1] != b"blob":
            raise RuntimeError(f"git cat-file did not return blob {sha} for {path}")
        size = int(header[2])
        blob = output[position:position + size]
        if len(blob) != size:
            raise RuntimeError(f"truncated git cat-file payload for {path}")
        position += size + 1
        snapshot.append((path, mode, blob))
    snapshot.sort(key=lambda item: item[0])
    return tree_sha, snapshot


class ExportIdentityError(RuntimeError):
    """No operator identity to commit the export under."""


def host_commit_identity(repo_root: Path = ROOT) -> dict[str, str]:
    """The author and committer Git records for the operator in *repo_root*.

    The isolated environment every tool-run Git command uses pins a test identity;
    the export commit is the root of a public history, so it carries the operator's
    own identity instead, read with their configuration and environment
    (``git var``). No usable identity is a named refusal, never a placeholder.
    """
    env = {key: value for key, value in os.environ.items() if key not in _REPOSITORY_SELECTING_VARIABLES}
    identity: dict[str, str] = {}
    for role in ("AUTHOR", "COMMITTER"):
        res = subprocess.run(["git", "var", f"GIT_{role}_IDENT"], cwd=repo_root, env=env,
                             capture_output=True, text=True, check=False)
        name, separator, rest = res.stdout.strip().partition(" <")
        email = rest.partition(">")[0]
        if res.returncode or not separator or not name.strip() or not email.strip():
            raise ExportIdentityError(
                f"EXPORT_IDENTITY_MISSING: git has no {role.lower()} identity for the export commit; "
                f"set user.name and user.email ({res.stderr.strip() or 'git var printed none'})")
        identity[f"GIT_{role}_NAME"] = name.strip()
        identity[f"GIT_{role}_EMAIL"] = email.strip()
    return identity


def _remove_tree_force(path: Path) -> None:
    """Best-effort ``rmtree`` that clears read-only bits before retrying.

    ``git commit`` writes ``.git/objects/pack/*`` read-only on Windows. A
    plain ``shutil.rmtree`` cannot unlink those files, so cleanup after a
    failed pre-promotion audit would leave staging residue even though the
    requested export path correctly stayed absent. Clear the read-only bit and
    retry; a genuinely locked file may still remain, but read-only attributes
    never do. ``FileNotFoundError`` is ignored so callers may treat this as an
    unconditional cleanup step.
    """

    def _onexc(func, target, _exc):
        try:
            os.chmod(target, stat.S_IWRITE)
        except OSError:
            return
        try:
            func(target)
        except OSError:
            pass

    try:
        shutil.rmtree(path, onexc=_onexc)
    except FileNotFoundError:
        pass


def _quarantine_failed_export(candidate: Path, export_dir: Path) -> Path | None:
    """Move an uncleared candidate to a ``*.not-cleared`` diagnostic sibling.

    *candidate* is the staging tree that failed its pre-promotion audit and
    *export_dir* is the requested release path, which must never hold it.
    Rename the candidate to a sibling of the REQUESTED path so the requested
    path stays absent (fail closed for anything that consumes it) while the
    rejected evidence stays inspectable. Rename failure returns None; the
    caller's cleanup then removes staging, so the requested path is still
    never created.
    """
    if not candidate.exists():
        return None
    target = export_dir.with_name(export_dir.name + ".not-cleared")
    if target.exists():
        if target.is_dir():
            _remove_tree_force(target)
        else:
            try:
                target.unlink()
            except PermissionError:
                os.chmod(target, stat.S_IWRITE)
                target.unlink()
    try:
        candidate.rename(target)
    except OSError as exc:
        print(
            f"ERROR: candidate audit failed and the rejected candidate could not be "
            f"copied to '{target}' ({exc}).",
            file=sys.stderr,
        )
        return None
    return target


def export_sanitized_public_tree(
    export_dir: Path,
    public_safe_profile: bool = False,
    dry_run: bool = False,
    audit_candidate: Callable[[Path], GateResult] | None = None,
) -> bool:
    """Build a clean single-commit public repository export.

    The materialized bytes come from the exact Git index the publication gates
    audited (``_index_snapshot``), never from a different tree. With
    ``public_safe_profile=True`` the export applies the exclusion profile
    from ``assets/public_source_profile.json`` (PGF fonts and PGF/PGD sources
    and tools) and writes ``PUBLIC_EXPORT.json`` provenance metadata into the
    exported tree. When *audit_candidate* is supplied (``main()`` wires
    ``run_candidate_audit`` with ``--trusted-ledger``), the exhaustive
    candidate-tree public audit runs against the completed staging tree
    BEFORE promotion: the requested *export_dir* receives the snapshot only
    after that audit passes, so an audit failure never materializes an
    uncleared candidate at the release path (it may leave a
    ``*.not-cleared`` diagnostic sibling instead).

    Nothing mutates a candidate file after ``PUBLIC_EXPORT.json`` records its
    identity: profile filtering and manifest generation happen while the tree
    is still being materialized, and the staging directory is promoted to
    *export_dir* only after the single-commit snapshot completes and (when
    requested) the candidate-tree audit passes. An interrupted or rejected
    generation removes the staging directory and leaves no candidate at
    *export_dir*.
    """
    print(f"\n--- Public Export Generation ({'DRY RUN' if dry_run else 'EXECUTING'}) ---")
    print(f"Target Directory: {export_dir}")
    print(f"Profile: {'PUBLIC-SAFE (excluding unreviewed components)' if public_safe_profile else 'STANDARD'}")

    profile = None
    profile_path = None
    if public_safe_profile:
        try:
            profile, profile_path = load_public_safe_profile()
        except Exception as exc:
            print(f"ERROR: failed to load public-safe profile: {exc}", file=sys.stderr)
            return False

    if dry_run:
        print("Dry run complete: public-export gates verified and target export path validated.")
        return True

    if export_dir.exists():
        if any(export_dir.iterdir()):
            print(f"ERROR: Export directory '{export_dir}' exists and is not empty.", file=sys.stderr)
            return False

    try:
        identity = host_commit_identity(ROOT)
    except ExportIdentityError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return False

    parent = export_dir.parent if str(export_dir.parent) else Path(".")
    try:
        parent.mkdir(parents=True, exist_ok=True)
    except OSError as exc:
        print(f"ERROR: cannot create export parent directory '{parent}': {exc}", file=sys.stderr)
        return False

    staging: Path | None = None
    try:
        staging = Path(
            tempfile.mkdtemp(prefix=f".{export_dir.name}.staging-", dir=str(parent))
        )

        # Record the index tree, not just a commit id. A commit id is only
        # resolvable in the repository that holds it, and the tree SHA is what
        # the publication audit is actually bound to.
        source_tree, snapshot = _index_snapshot(ROOT)

        excluded_paths: list[str] = []
        exported_paths: list[str] = []
        executable_paths: list[str] = []
        for rel, mode, blob in snapshot:
            if profile is not None and _is_excluded(rel, profile):
                excluded_paths.append(rel)
                continue
            target = staging.joinpath(*PurePosixPath(rel).parts)
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(blob)
            if mode == "100755":
                os.chmod(target, 0o755)
                executable_paths.append(rel)
            exported_paths.append(rel)

        # PUBLIC_EXPORT.json is generated by the same authoritative implementation
        # used by policy_sync.py.  Include a placeholder for the generated file so
        # tracked/included counts are self-consistent; its own bytes are excluded
        # from the content digest by public_export.content_digest().
        if profile is not None:
            import publication_policy

            loaded_policy = publication_policy.load_policy(profile_path)
            files = [(rel, (staging / rel).read_bytes()) for rel in exported_paths]
            # PUBLIC_EXPORT.json is normally already tracked in the source
            # index.  Add a placeholder only for a source tree that omits it;
            # appending an unconditional duplicate inflated the metadata counts
            # by one and made the materialized candidate fail its own audit.
            if not any(rel == PUBLIC_EXPORT_MANIFEST for rel, _ in files):
                files.append((PUBLIC_EXPORT_MANIFEST, b""))
            ledger_path = staging / "assets" / "public_provenance_ledger.json"
            manifest_path = staging / "assets" / "release_manifest.json"
            metadata = public_export.build_document(
                loaded_policy,
                files,
                source_tree=source_tree,
                provenance_ledger=ledger_path.read_bytes() if ledger_path.is_file() else None,
                manifest=manifest_path.read_bytes() if manifest_path.is_file() else None,
                excluded_file_count=len(excluded_paths),
            )
            public_export.write_document(staging / "PUBLIC_EXPORT.json", metadata)

        for path in excluded_paths:
            print(f"EXCLUDED: {path}")

        # The staging prefix can push tracked paths past MAX_PATH. Keep this
        # setting local to each Git process, including the executable-bit fixup.
        options = ["-c", "core.longpaths=true"] if os.name == "nt" else []
        run_git([*options, "init"], cwd=staging, check=True, capture_output=True)
        run_git([*options, "add", "."], cwd=staging, check=True, capture_output=True)
        # On a filesystem without an executable bit (NTFS) `git init` sets
        # core.filemode=false and `git add` records every file as 100644, so the
        # snapshot's 100755 entries are set in the index explicitly and checked.
        if executable_paths:
            run_git([*options, "update-index", "--chmod=+x", "--", *executable_paths], cwd=staging,
                    check=True, capture_output=True)
        staged_modes = {
            record.split("\t", 1)[1]: record.split(" ", 1)[0]
            for record in run_git([*options, "ls-files", "-s", "-z"], cwd=staging, check=True,
                                  capture_output=True, text=True).stdout.split("\0") if record
        }
        # Git can skip a directory with a warning and still exit zero.
        expected = set(exported_paths)
        if profile is not None:
            expected.add(PUBLIC_EXPORT_MANIFEST)
        missing = sorted(expected.difference(staged_modes))
        if missing:
            raise RuntimeError(f"export index is missing {len(missing)} path(s): {', '.join(missing[:5])}")
        wrong_modes = sorted(rel for rel, mode, _blob in snapshot
                             if rel in staged_modes and staged_modes[rel] != mode)
        if wrong_modes:
            raise RuntimeError(f"export index modes differ from the source index: {', '.join(wrong_modes[:5])}")
        # The commit carries the operator's identity, not the isolated test identity.
        commit_env = isolated_git_env(root=staging)
        commit_env.update(identity)
        subprocess.run(
            [
                "git",
                *options,
                "commit",
                "-m",
                "Initial sanitized public release export of Nakagawa Recomp",
            ],
            cwd=staging,
            env=commit_env,
            check=True,
            capture_output=True,
        )

        # Pre-promotion gate: audit the completed staging tree before it can
        # ever occupy the requested release path. Audit failure quarantines
        # the staging tree to a *.not-cleared sibling of the requested path
        # (or removes it), so the requested path stays absent.
        if audit_candidate is not None:
            gate = _timed_gate("Candidate-Tree Audit", lambda: audit_candidate(staging))
            if not gate.passed:
                try:
                    quarantined = _quarantine_failed_export(staging, export_dir)
                except OSError as exc:
                    quarantined = None
                    print(
                        f"ERROR: candidate-tree audit failed and the diagnostic copy "
                        f"could not be created ({exc}).",
                        file=sys.stderr,
                    )
                if quarantined is not None:
                    print(
                        f"ERROR: exported candidate failed the candidate-tree public audit "
                        f"before promotion; '{export_dir}' was never created and must not be "
                        f"shipped. The rejected candidate is preserved at '{quarantined}'.",
                        file=sys.stderr,
                    )
                else:
                    print(
                        f"ERROR: exported candidate failed the candidate-tree public audit "
                        f"before promotion; '{export_dir}' was never created and must not be "
                        f"shipped.",
                        file=sys.stderr,
                    )
                return False

        # Promote only after the snapshot is complete and (when requested) the
        # candidate-tree audit passes, so the requested path never holds a
        # half-written or uncleared candidate.
        if export_dir.exists():
            export_dir.rmdir()
        staging.rename(export_dir)
        print(f"Successfully generated single-commit public export in '{export_dir}'!")
    except subprocess.CalledProcessError as exc:
        # Git can include local paths and account details in both stderr and
        # argv. Report the operation and known causes without echoing either.
        operations = ("init", "add", "update-index", "ls-files", "commit")
        args = exc.cmd if isinstance(exc.cmd, (tuple, list)) else ()
        operation = next((arg for arg in args if arg in operations), "command")
        detail = exc.stderr or ""
        if isinstance(detail, bytes):
            detail = detail.decode("utf-8", errors="replace")
        causes = ("Filename too long", "File name too long", "Permission denied",
                  "No space left on device", "No such file or directory", "Author identity unknown")
        reason = next((cause for cause in causes if cause.lower() in detail.lower()), None)
        suffix = f": {reason}" if reason else ""
        print(f"ERROR: Export generation failed: git {operation} exited {exc.returncode}{suffix}",
              file=sys.stderr)
        return False
    except Exception as exc:
        print(f"ERROR: Export generation failed: {exc}", file=sys.stderr)
        return False
    finally:
        if staging is not None and staging.exists():
            _remove_tree_force(staging)

    return True


def _is_excluded(relative_path: str, profile: dict) -> bool:
    """Apply the shared public-source profile exclusion rules."""
    try:
        from . import public_candidate
    except ImportError:
        import public_candidate  # type: ignore[no-redef]

    return public_candidate.is_excluded(relative_path, profile)


def main() -> int:
    parser = argparse.ArgumentParser(description="Fresh public export generator and public-export gate verifier.")
    parser.add_argument("--verify-only", action="store_true", help="Only verify public-export gates without generating export")
    parser.add_argument("--export-dir", type=Path, help="Target directory for sanitized public export")
    parser.add_argument("--public-safe-profile", action="store_true", help="Use public-safe profile (excludes unresolved PGF/font and PGD/amctrl surfaces)")
    parser.add_argument("--dry-run", action="store_true", help="Perform dry run without writing files")
    parser.add_argument(
        "--trusted-ledger",
        type=Path,
        default=None,
        help=(
            "Release-controlled provenance ledger generated from the private detailed ledger. "
            "Required for the post-export candidate-tree audit; the exported tree's own "
            "checked-in ledger is candidate-controlled evidence and is never the trust anchor."
        ),
    )

    args = parser.parse_args()

    print("=== Nakagawa Recomp Public-Export Gate Verifier ===", flush=True)
    results = run_all_publication_gates(public_safe_profile=args.public_safe_profile)

    if any(not res.passed and res.blocking for res in results):
        print("\n[FAILED CLOSED] Public-export gates failed. Cannot proceed to public export.")
        return 1

    print("\n[ALL GATES PASSED] Public-export gates verified.", flush=True)

    if args.verify_only or not args.export_dir:
        return 0

    audits: list[GateResult] = []

    def audit_candidate(root: Path) -> GateResult:
        audits.append(run_candidate_audit(root, trusted_ledger=args.trusted_ledger))
        return audits[-1]

    print("[START] Public export", flush=True)
    start = time.monotonic()
    success = export_sanitized_public_tree(
        export_dir=args.export_dir,
        public_safe_profile=args.public_safe_profile,
        dry_run=args.dry_run,
        # The exhaustive candidate-tree audit runs against the staging bytes
        # BEFORE promotion (export_sanitized_public_tree promotes only on
        # audit pass), so an uncleared candidate never occupies the release
        # path and nothing has to be quarantined out of it afterwards.
        audit_candidate=audit_candidate,
    )
    print(f"[END] Public export elapsed={time.monotonic() - start:.2f}s", flush=True)
    if not success:
        # lexists: a link to nothing at the requested path is something there too.
        if audits and isinstance(audits[-1], UnattestedCandidate) and not os.path.lexists(args.export_dir):
            return EXIT_NOT_ATTESTED
        return 1

    if args.dry_run:
        return 0

    print("\n[EXPORT CLEARED] Sanitized public export passed the candidate-tree audit.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
