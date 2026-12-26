#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Verify a candidate tree's public provenance against external authority.

``provenance_ledger.py --check`` validates the checked-in public ledger
*structurally* and says so explicitly: it "cannot authenticate attestation
claims by itself".  ``publish_audit.py --provenance-ledger`` authenticates by
byte-matching a release-controlled public snapshot, which only exists for a
tree the release process already blessed.  Neither one can run in ordinary pull
request CI, so until this tool existed the merge path verified only that the
candidate agreed with itself.

This tool closes that gap.  It is the *verifier*, never a candidate-controlled
generator: its normal mode verifies a committed ledger, while ``--ephemeral``
generates fresh ledger/export bytes only in a caller-supplied temporary
directory.  It writes no repository artifact and treats every byte of the
candidate tree as untrusted input.

Trust boundary
--------------

Trusted (never candidate-controlled):

* this file, executed from the base/trusted ref, not from the candidate;
* the detailed implementation ledger, supplied as an external file that must
  live outside the candidate repository;
* the publication policy and previous public baseline, read from the trusted
  base commit or an externally bound snapshot rather than from the candidate's
  working tree;
* when a candidate changes policy, an externally supplied blessed copy of the
  candidate policy and a separately bound policy-delta authority;
* the canonical generator imported from this trusted checkout.

Untrusted (data only, never executed, never a trust anchor):

* every blob in the candidate tree, including its ``.github/`` workflows, its
  copy of this file, its policy, and any legacy public ledger/export.

The candidate tree is read through ``git cat-file`` and is never checked out,
so no candidate hook, build file, or module can run in the verifier's process.

Rule tiers
----------

Tier A -- absolute, whole tree, never grandfathered:

``LEDGER_SCHEMA``
    the candidate ledger is structurally valid, has no duplicates, and declares
    no ``unresolved`` path.
``LEDGER_COVERAGE``
    the ledger's paths are exactly the policy-included paths of the candidate
    tree.  A new public file cannot arrive without an entry, and an entry
    cannot survive its file.
``CONTENT_MISMATCH``
    every entry's ``sha256`` equals the SHA-256 of the candidate blob.  This is
    what binds the verdict to the exact bytes under review.
``TRUSTED_RECORD_UNRESOLVED``
    a ``record_id`` the candidate ledger names does not resolve to trusted
    authority covering that exact path.  Absent record and non-covering record
    deliberately share one code and one wording, and the claimed id is not
    echoed, so the gate is not an oracle for which private ids exist.
``TRUSTED_SCOPE_VIOLATION``
    the candidate narrowed the protected universe, or left a new
    implementation-bearing path outside it.  Scope is anchored to the trusted
    base policy over the trusted base tree and may only ever widen; letting the
    candidate policy decide was a complete bypass of every rule below.
``INCLUDED_PATH_UNTRACKED``
    the profile declares a path as published and the candidate tree has no
    such file, so the path left the audited universe with no ledger entry and no
    inherited claim.  The declaration must resolve to a tracked file or be
    removed from the profile in the same change; a declaration the trusted base
    already could not resolve is reported rather than blamed on the change.
``CLASSIFICATION_DOWNGRADE``
    a path authority still calls implementation was relabelled into a class
    that is not content-gated.
``EXPORT_FIELD_MISMATCH``
    the public export disagrees with a full canonical recomputation from the
    candidate tree.  Checking one digest let every other field be forged.
``MERGE_BASE_STALE``
    the base is not an ancestor of the candidate, so the tree that would result
    from merging is not the tree this run attested.
``POLICY_SUBSTITUTION``
    the candidate policy is loadable and never removes an exclusion that the
    trusted policy carries without an externally blessed policy and an exact
    policy-delta authority.  Publication scope may tighten in a pull request;
    it may not loosen behind the gate's back without that separate authority.
``TRUSTED_WORKFLOW_WEAKENED`` / ``CI_CONTEXT_COLLISION``
    the candidate does not disarm this gate's own workflow, and no other
    candidate workflow declares the gate's required check name.  Required
    status checks are matched by context name, so a second job answering to the
    same name is a merge-path bypass and is refused.

Tier B -- the grandfathering predicate.

The trusted authority derives exactly one claim for a path.  A candidate claim
that disagrees with it survives **only while both halves of the reviewed state
are frozen**: the claim as the trusted *base ledger* recorded it, and the bytes
as the trusted *base tree* recorded them.

``CLAIM_UNBACKED``
    the claim is new or changed and does not match what authority derives.
``CONTENT_UNATTESTED``
    the claim is inherited unchanged, but the bytes are not the reviewed bytes.
    Freezing the claim alone would let a candidate modify implementation
    content, update the public hash coherently, and inherit an attestation that
    was never made about those bytes.  Content identity is therefore part of
    the tuple, not a side note.

Tier B2 -- path-authorized implementation content.

An exact trusted record authorizes an implementation *path*.  The candidate
still has to bind its public ledger to the actual Git bytes and pass the
ordinary export, policy, scope, and CI checks, but it does not need a second
private approval for every later digest.  This removes the duplicate
per-revision approval that made routine implementation work wait on authority
maintenance while preserving the independent path decision.

New implementation paths still need exact external path authority; wildcard
records remain inert for classification.  The legacy ``reviewed_blobs`` array
is accepted as optional audit history.  ``--require-reviewed-blobs`` restores
the former exact-digest gate for a deliberately higher-assurance run, but is
not part of the normal merge/readiness path.

Implementation classes and added or changed executable/security-sensitive paths
require an exact trusted path record. Documentation, configuration,
non-executable fixtures and public metadata are classified by what a file *is*,
re-derived every run, and need no per-revision approval.

Tier C -- reported, non-fatal:

    paths where both halves are frozen and the claim still disagrees with
    authority.  Each carries a ``backing`` value naming what the authority does
    say about it, because that decides the remedy: ``exact`` or
    ``deterministic`` backing means the public entry can simply be corrected;
    ``blanket`` or ``none`` means a trusted record has to exist first.  Tier B
    guarantees this set can never grow.

Output discipline
-----------------

The trusted detailed ledger is private.  This tool prints only data that is
already public -- repository paths, record ids that the public ledger itself
names, classification names, and finding codes -- plus a SHA-256 of the trusted
ledger bytes for run-to-run comparison.  Record and approval bodies -- every
descriptive, evidentiary, ownership and review field they carry -- are never
printed and never written to the JSON verdict.
"""

from __future__ import annotations

import argparse
import contextlib
from dataclasses import dataclass
import hashlib
import json
import posixpath
import re
import subprocess
import sys
import tempfile
import threading
import unicodedata
from fnmatch import fnmatchcase
from pathlib import Path

try:
    from .nk_core.git_isolation import isolated_git_env
    from .provenance_ledger import (
        ALLOWED_CLASSES as ALLOWED_CLASSES, RefreshError, _admission_requires_implementation,
        _canonical_json_bytes, _class_for, _classify_policy_delta, _read_policy_delta_authority,
        admission_claim, claims_ledger, claims_ledger_bytes, derive_policy_delta_v3, is_claims_ledger,
        is_derived_policy_delta, is_policy_delta_v4, policy_delta_v3_bytes, policy_delta_v3_name,
        policy_delta_v4_key, validate_ledger, verify_derived_policy_delta,
        _check_derived_delta_preconditions, canonical_profile_bytes, rule_admits_test_file,
        is_rule_test_path, rule_listed_paths, rule_refusal_for_test_file, split_rule_test_files,
        PUBLIC_LABEL_SET, public_label, public_label_set_of, relabel_public_ledger,
    )
    from .publish_audit import load_release_manifest_bytes, requires_byte_binding
    from .public_export import EXPORT_TREE_DERIVED_FIELDS as _EXPORT_TREE_DERIVED_FIELDS
    from .public_export import build_control_document as _build_control_document
    from .public_export import build_document as _build_export_document
    from .publication_policy import Policy, PolicyError, load_policy
except ImportError:
    from nk_core.git_isolation import isolated_git_env  # type: ignore[no-redef]
    from provenance_ledger import (  # type: ignore[no-redef]
        ALLOWED_CLASSES as ALLOWED_CLASSES, RefreshError, _admission_requires_implementation,
        _canonical_json_bytes, _class_for, _classify_policy_delta, _read_policy_delta_authority,
        admission_claim, claims_ledger, claims_ledger_bytes, derive_policy_delta_v3, is_claims_ledger,
        is_derived_policy_delta, is_policy_delta_v4, policy_delta_v3_bytes, policy_delta_v3_name,
        policy_delta_v4_key, validate_ledger, verify_derived_policy_delta,
        _check_derived_delta_preconditions, canonical_profile_bytes, rule_admits_test_file,
        is_rule_test_path, rule_listed_paths, rule_refusal_for_test_file, split_rule_test_files,
        PUBLIC_LABEL_SET, public_label, public_label_set_of, relabel_public_ledger,
    )
    from publish_audit import load_release_manifest_bytes, requires_byte_binding  # type: ignore[no-redef]
    from public_export import EXPORT_TREE_DERIVED_FIELDS as _EXPORT_TREE_DERIVED_FIELDS  # type: ignore[no-redef]
    from public_export import build_control_document as _build_control_document  # type: ignore[no-redef]
    from public_export import build_document as _build_export_document  # type: ignore[no-redef]
    from publication_policy import Policy, PolicyError, load_policy  # type: ignore[no-redef]

#: The policy digest and the two ``tree_derived_fields`` lists a committed
#: control may record, derived as ``public_export`` derives them (its
#: ``POLICY_DIGEST_FIELD`` and ``EXPORT_TREE_DERIVED_FIELDS_WITH(OUT)_POLICY_DIGEST``;
#: a test pins them equal).  They are built here from the one imported list so
#: the dual import above stays as it is.
_POLICY_DIGEST_FIELD = "policy_sha256"
_TREE_DERIVED_WITH_POLICY_DIGEST = tuple(sorted(set(_EXPORT_TREE_DERIVED_FIELDS) | {_POLICY_DIGEST_FIELD}))
_TREE_DERIVED_WITHOUT_POLICY_DIGEST = tuple(
    field for field in _EXPORT_TREE_DERIVED_FIELDS if field != _POLICY_DIGEST_FIELD
)

#: Paths the ledger deliberately carries without a content hash: they are the
#: generated outputs whose own bytes depend on the ledger.
UNHASHED_PATHS = frozenset({"assets/public_provenance_ledger.json", "PUBLIC_EXPORT.json"})

LEDGER_PATH = "assets/public_provenance_ledger.json"
POLICY_PATH = "assets/public_source_profile.json"
EXPORT_PATH = "PUBLIC_EXPORT.json"
MANIFEST_PATH = "assets/release_manifest.json"
CONTROL_PATHS = frozenset({LEDGER_PATH, EXPORT_PATH})
#: The verifier's scratch outputs: the committed (claims) ledger, which ``ci_controls.sh --adopt``
#: copies into a candidate, and the full hashed generation, which a release passes to
#: ``build_public_export.py --trusted-ledger`` as its content anchor.
LEDGER_OUTPUT_NAME = "public_provenance_ledger.json"
HASHED_LEDGER_OUTPUT_NAME = "public_provenance_ledger.hashed.json"

# A baseline supplied in the integration-time workflow is either the exact
# legacy ledger blob from the trusted base (compatibility window), or this
# explicit envelope.  The envelope is what lets the external baseline survive
# after the legacy path is removed from the repository.
BASELINE_KIND = "public-provenance-baseline"
BASELINE_SCHEMA_VERSION = 1

#: The workflow that runs this verifier, and the required status check it
#: reports under.  The context is matched in a candidate workflow as one byte
#: run and against every static YAML spelling of it (``_names_reserved_context``).
TRUSTED_WORKFLOW = ".github/workflows/provenance-attestation.yml"
TRUSTED_CONTEXT = "Trusted provenance attestation"
WORKFLOW_PREFIX = ".github/workflows/"

#: The one-character escapes of a YAML double-quoted scalar (YAML 1.2, section 5.7).
_YAML_ESCAPES = {
    "0": "\0", "a": "\a", "b": "\b", "t": "\t", "\t": "\t", "n": "\n", "v": "\v",
    "f": "\f", "r": "\r", "e": "\x1b", " ": " ", '"': '"', "/": "/", "\\": "\\",
    "N": "\x85", "_": "\xa0", "L": "\u2028", "P": "\u2029",
}
# ``\xHH``, ``\uHHHH`` and ``\UHHHHHHHH``; an escaped line break, which joins the next line
# with its leading white space dropped; or a one-character escape.
_YAML_ESCAPE = re.compile(
    r"\\(?:x([0-9A-Fa-f]{2})|u([0-9A-Fa-f]{4})|U([0-9A-Fa-f]{8})|(\r\n?[ \t]*|\n[ \t]*)|(.))",
    re.DOTALL,
)

#: The only events the trusted workflow may list.  ``pull_request_target`` and
#: ``workflow_run`` always run the default branch's copy of the workflow.
#: ``workflow_dispatch`` runs the copy at the ref a write-access user picks; the
#: CI verdict accepts such a run only from the default branch.  Every other event
#: is refused: ``pull_request``, ``push`` and ``merge_group`` would run a copy the
#: candidate controls, and nothing else is needed.
TRUSTED_WORKFLOW_EVENTS = frozenset({"pull_request_target", "workflow_run", "workflow_dispatch"})
#: One of these must remain, or no pull request is attested until someone
#: dispatches the workflow by hand.
TRUSTED_WORKFLOW_PULL_REQUEST_EVENTS = frozenset({"pull_request_target", "workflow_run"})

# The trusted workflow's top-level keys, each as a plain key at column 0. Anything else at
# column 0 is refused: a quoted or escaped key, ``true`` (how YAML 1.1 reads a bare ``on``), a
# merge key, a flow collection, or the tail of a multi-line scalar that hides the real keys.
_WORKFLOW_KEYS = frozenset({"name", "run-name", "on", "permissions", "concurrency", "env", "defaults", "jobs"})
# A lone carriage return, which YAML reads as a line break, and the characters ``str.splitlines``
# breaks at and YAML does not. A file with any of them is refused, so this reader and a YAML
# reader agree on where each line ends.
_FOREIGN_LINE_BREAKS = ("\r", "\x0b", "\x0c", "\x1c", "\x1d", "\x1e", "\x85", "\u2028", "\u2029")
# A whole ``key:`` line whose value, if any, ends on the same line: a plain scalar, a quoted scalar
# that is closed, or a flow sequence that is closed. A value left open (a quote, a bracket, a block
# scalar) continues on later lines, and such a line in column 0 can read like a key.
_QUOTED = r'"[^"\\]*"' + "|" + r"'[^']*'"
_ITEM = "(?:" + _QUOTED + "|[A-Za-z0-9_.-]+)"
_ONE_LINE_VALUE = (
    "(?:" + _QUOTED
    + r"|\{ *\}"
    + r"|\[ *(?:" + _ITEM + " *(?:, *" + _ITEM + r" *)*)?\]"
    + "|[A-Za-z0-9](?:(?!: | #).)*(?<!:)"
    + ")"
)
_KEY_LINE = re.compile("( *)([A-Za-z_][A-Za-z0-9_-]*):(?: +" + _ONE_LINE_VALUE + ")?(?: +#.*)?")
_EVENT_LINE = re.compile(" {2}([a-z_]+):(?: +#.*)?")

#: Classes that assert something about implementation provenance.  Anything
#: else is a deterministic statement about what a file *is*.
IMPLEMENTATION_CLASSES = frozenset({
    "project_authored_attested",
    "upstream_derived",
    "generated_from_public_source",
})


def _exact_record_finding_for_change(
    path: str,
    *,
    base_blobs: dict[str, bytes],
    candidate_blobs: dict[str, bytes],
    exact_records: dict[str, dict],
) -> str | None:
    record = exact_records.get(path)
    unchanged = path in base_blobs and base_blobs[path] == candidate_blobs.get(path)
    if record is None and is_rule_test_path(path):
        # A test with no exact record stands on the trusted test-file class rule alone. A new or
        # changed one needs the rule to admit these bytes; one the base ledger lists under the
        # rule needs it at every head, whether or not its own bytes changed, because another
        # file can start to name it (with no readable base ledger, every unrecorded test the rule
        # admits at the base counts). An unchanged test the base lists otherwise keeps its claim.
        if not unchanged:
            return None if rule_admits_test_file(path, candidate_blobs) else "TRUSTED_PATH_MISSING"
        if path in rule_listed_paths(base_blobs, exact_records):
            return None if rule_admits_test_file(path, candidate_blobs) else "TEST_RULE_REFUSED"
        return None
    if unchanged:
        return None
    if not _admission_requires_implementation(path):
        return None
    if record is None:
        return "TRUSTED_PATH_MISSING"
    classification, _ = _class_for(path, record)
    if classification not in IMPLEMENTATION_CLASSES:
        return "TRUSTED_PATH_UNQUALIFIED"
    return None


class VerifyError(RuntimeError):
    """A fail-closed error in the verifier's own inputs."""

    def __init__(self, code: str, message: str) -> None:
        super().__init__(message)
        self.code = code


class Finding:
    """One fatal or reported observation about the candidate tree."""

    __slots__ = ("code", "path", "detail", "fatal", "maintainer_action")

    def __init__(self, code: str, path: str, detail: str, *, fatal: bool = True,
                 maintainer_action: bool = False) -> None:
        self.code = code
        self.path = path
        self.detail = detail
        self.fatal = fatal
        # True when a maintainer, not the pull-request author, is the only party
        # who can clear this.  It never relaxes the verdict: the finding stays
        # fatal and fails closed.  It only lets the report say who has to act,
        # so "add a file" does not read to a contributor as "your change is
        # wrong".  See MAINTAINER_ACTION_CODES.
        self.maintainer_action = maintainer_action

    def as_dict(self) -> dict:
        return {
            "code": self.code,
            "path": self.path,
            "detail": self.detail,
            "fatal": self.fatal,
            "maintainer_action": self.maintainer_action,
        }


def _git(repo: Path, *args: str) -> bytes:
    result = subprocess.run(
        ["git", *args],
        cwd=repo,
        env=isolated_git_env(root=repo),
        capture_output=True,
        check=False,
    )
    if result.returncode:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        raise VerifyError("GIT_ERROR", detail or f"git {' '.join(args)} failed")
    return result.stdout


def _is_ancestor(repo: Path, ancestor: str, descendant: str) -> bool:
    result = subprocess.run(
        ["git", "merge-base", "--is-ancestor", ancestor, descendant],
        cwd=repo,
        env=isolated_git_env(root=repo),
        capture_output=True,
        check=False,
    )
    return result.returncode == 0


def _rev_tree(repo: Path, rev: str) -> str:
    sha = _git(repo, "rev-parse", "--verify", "--quiet", rev + "^{tree}").decode("ascii").strip()
    if len(sha) != 40:
        raise VerifyError("TREE_INVALID", f"selector did not resolve to a Git tree: {rev}")
    return sha


def _rev_commit(repo: Path, rev: str) -> str:
    sha = _git(repo, "rev-parse", "--verify", "--quiet", rev + "^{commit}").decode("ascii").strip()
    if len(sha) != 40:
        raise VerifyError("COMMIT_INVALID", f"selector did not resolve to a commit: {rev}")
    return sha


#: Ceilings on what one candidate tree may make this verifier hold in memory.
#: The gate runs on a hosted runner against a tree an untrusted author
#: controls, so "read every blob" needs a stated bound rather than an implicit
#: one, and the bound has to bite *before* the bytes are materialized.
#:
#: Measured on this repository at the fourth-pass HEAD: 658 paths, longest path
#: 68 bytes, longest component 38 bytes, deepest path 9 components, largest
#: blob 2 MiB, 14.8 MB of content, ~30 KB of path text.  Every ceiling below
#: leaves at least an order of magnitude of headroom over that.
MAX_TREE_PATHS = 50_000
MAX_TREE_BYTES = 512 * 1024 * 1024
MAX_BLOB_BYTES = 64 * 1024 * 1024
MAX_PATH_BYTES = 512
MAX_COMPONENT_BYTES = 255
MAX_PATH_DEPTH = 32
MAX_TREE_PATH_BYTES = 8 * 1024 * 1024
MAX_JSON_BYTES = 32 * 1024 * 1024
MAX_REVIEWED_BLOBS = 100_000
#: How long a git that has ended its output may take to exit, and how much of its
#: error text a failure report quotes.
GIT_EXIT_TIMEOUT_SECONDS = 60
MAX_GIT_STDERR_BYTES = 64 * 1024


def _reject_duplicate_keys(pairs: list[tuple[str, object]]) -> dict:
    """``object_pairs_hook`` that refuses a repeated key.

    ``json.loads`` keeps the last value for a duplicated key.  Two readers that
    disagree about which one wins -- this verifier and whatever consumes the
    artifact downstream -- is a place to smuggle a second value past review, so
    a document that contains one at all is refused before any semantics run.
    """
    seen: set[str] = set()
    for key, _value in pairs:
        if key in seen:
            raise ValueError(f"duplicate JSON object key: {key!r}")
        seen.add(key)
    return dict(pairs)


def strict_json(raw: bytes, *, code: str, label: str) -> dict:
    """Parse a security-relevant JSON document, failing closed on ambiguity."""
    if len(raw) > MAX_JSON_BYTES:
        raise VerifyError(code, f"{label} exceeds the {MAX_JSON_BYTES} byte ceiling")
    try:
        document = json.loads(raw.decode("utf-8"), object_pairs_hook=_reject_duplicate_keys)
    except UnicodeDecodeError as error:
        raise VerifyError(code, f"{label} is not valid UTF-8") from error
    except ValueError as error:
        raise VerifyError(code, f"{label} is not valid JSON: {error}") from error
    if not isinstance(document, dict):
        raise VerifyError(code, f"{label} must be a JSON object")
    return document


#: Characters a repository path may never contain.  Backslash is excluded
#: because Git stores it as an ordinary byte while Windows reads it as a
#: separator, so the same tree would name two different files.
_FORBIDDEN_PATH_CHARS = frozenset({"\\", "\r", "\n"})


def canonical_path(path: object, *, code: str, label: str) -> str:
    """Return ``path`` if it is the one canonical spelling, else fail closed.

    Git permits almost any byte string as a path.  Provenance needs a single
    unambiguous identity per file, so this project accepts only NFC-normalized
    UTF-8 POSIX relative paths with no control characters and no dot
    components.  Anything else is refused rather than normalized: silently
    folding two distinct Git paths onto one identity would let a second file
    inherit the first one's approval.
    """
    if not isinstance(path, str) or not path:
        raise VerifyError(code, f"{label} does not name a path")
    raw = path.encode("utf-8")
    if len(raw) > MAX_PATH_BYTES:
        raise VerifyError(code, f"{label} path exceeds {MAX_PATH_BYTES} bytes")
    for character in path:
        if ord(character) < 0x20 or ord(character) == 0x7F:
            raise VerifyError(code, f"{label} path contains a control character")
        if character in _FORBIDDEN_PATH_CHARS:
            raise VerifyError(code, f"{label} path contains {character!r}")
    if unicodedata.normalize("NFC", path) != path:
        raise VerifyError(
            code, f"{label} path is not Unicode NFC normalized; two spellings of one name",
        )
    if path.startswith("/") or path.endswith("/"):
        raise VerifyError(code, f"{label} path is not repository-relative")
    components = path.split("/")
    if len(components) > MAX_PATH_DEPTH:
        raise VerifyError(code, f"{label} path is deeper than {MAX_PATH_DEPTH} components")
    for component in components:
        if component in ("", ".", ".."):
            raise VerifyError(code, f"{label} path has an empty or dot component")
        if len(component.encode("utf-8")) > MAX_COMPONENT_BYTES:
            raise VerifyError(code, f"{label} path component exceeds {MAX_COMPONENT_BYTES} bytes")
    return path


def _stream_tree_entries(repo: Path, tree_sha: str):
    """Yield (path, object_id) from ``git ls-tree``, bounded as it streams.

    ``subprocess.run`` would buffer the whole listing before a single check
    could run, so an attacker-shaped tree would be materialized first and
    rejected second. Reading incrementally lets every ceiling bite on the way
    in, and lets the reader be killed the moment one does.
    """
    # stderr goes to a file, so a git that writes a lot of it can never block on a full pipe
    # while this reader waits for its listing or its exit.
    stderr_sink = tempfile.TemporaryFile()
    proc = subprocess.Popen(
        ["git", "ls-tree", "-r", "-z", "--full-tree", tree_sha], cwd=repo,
        env=isolated_git_env(root=repo),
        stdout=subprocess.PIPE, stderr=stderr_sink,
    )
    assert proc.stdout
    pending = b""
    count = 0
    path_bytes = 0
    complete = False
    status: int | None = None
    try:
        while True:
            chunk = proc.stdout.read(65536)
            if not chunk:
                break
            pending += chunk
            while True:
                terminator = pending.find(b"\0")
                if terminator < 0:
                    break
                item, pending = pending[:terminator], pending[terminator + 1:]
                if not item:
                    continue
                count += 1
                path_bytes += len(item)
                if count > MAX_TREE_PATHS:
                    raise VerifyError(
                        "TREE_TOO_LARGE",
                        f"tree has more than {MAX_TREE_PATHS} paths",
                    )
                if path_bytes > MAX_TREE_PATH_BYTES:
                    raise VerifyError(
                        "TREE_TOO_LARGE",
                        f"tree path text exceeds {MAX_TREE_PATH_BYTES} bytes",
                    )
                yield _parse_tree_entry(item)
            # A listing with no NUL at all is not a listing; do not grow forever.
            if len(pending) > MAX_PATH_BYTES * 4:
                raise VerifyError("TREE_INVALID", "Git tree listing is malformed")
        if pending.strip(b"\0"):
            raise VerifyError("TREE_INVALID", "Git tree listing ended mid-entry")
        complete = True
    finally:
        # Only an abandoned listing (a ceiling, a malformed entry, or a consumer that stops
        # early) stops git.  At EOF git may still be running its exit work after closing
        # stdout, so it is waited for and judged by its own exit status: killing it there
        # made a complete listing fail on Windows and hid a real failure on POSIX.
        if not complete and proc.poll() is None:
            proc.kill()
        proc.stdout.close()
        try:
            status = proc.wait(timeout=GIT_EXIT_TIMEOUT_SECONDS)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        stderr_sink.seek(0)
        stderr = stderr_sink.read(MAX_GIT_STDERR_BYTES)
        stderr_sink.close()
    if status is None:
        raise VerifyError(
            "GIT_ERROR", f"ls-tree did not exit within {GIT_EXIT_TIMEOUT_SECONDS} s of ending its listing")
    if status != 0:
        raise VerifyError(
            "GIT_ERROR",
            stderr.decode("utf-8", errors="replace").strip() or f"ls-tree failed (exit status {status})")


def _parse_tree_entry(item: bytes) -> tuple[str, str]:
    try:
        metadata, raw_path = item.split(b"\t", 1)
        mode, kind, object_id = metadata.split()
    except ValueError as error:
        raise VerifyError("TREE_INVALID", "Git tree contains a malformed entry") from error
    if kind != b"blob":
        # A gitlink is kind "commit"; a subtree is "tree". Neither has content
        # this gate can attest.
        raise VerifyError("TREE_INVALID", "verification supports regular Git blobs only")
    # A symlink is stored as a blob whose content is its target, so hashing one
    # would attest a pointer rather than the bytes it resolves to.
    if mode not in (b"100644", b"100755"):
        raise VerifyError(
            "TREE_INVALID",
            "tree contains a non-regular file (symlink or special mode); provenance is "
            "only defined over regular file content",
        )
    try:
        decoded = raw_path.decode("utf-8")
    except UnicodeDecodeError as error:
        raise VerifyError("TREE_INVALID", "Git tree contains a non-UTF-8 path") from error
    return canonical_path(decoded, code="TREE_INVALID", label="tree entry"), object_id.decode("ascii")


def _read_exact(stream, size: int) -> bytes:
    parts = []
    remaining = size
    while remaining:
        chunk = stream.read(min(remaining, 1024 * 1024))
        if not chunk:
            raise VerifyError("TREE_INVALID", "Git returned a truncated blob")
        parts.append(chunk)
        remaining -= len(chunk)
    return b"".join(parts)


def read_tree(repo: Path, tree_sha: str) -> dict[str, bytes]:
    """Read every blob of an immutable tree through Git's object database.

    ``git cat-file`` returns raw object bytes, so no ``.gitattributes`` filter,
    smudge driver, or other checkout-time hook runs. The tree is data, and it
    is read under explicit ceilings that are enforced as the bytes arrive
    rather than after the whole response is in memory.
    """
    requests: list[tuple[str, str]] = []
    seen: set[str] = set()
    for path, object_id in _stream_tree_entries(repo, tree_sha):
        if path in seen:
            raise VerifyError("TREE_INVALID", "Git tree contains a duplicate path")
        seen.add(path)
        requests.append((path, object_id))
    if not requests:
        return {}

    proc = subprocess.Popen(
        ["git", "cat-file", "--batch"], cwd=repo,
        env=isolated_git_env(root=repo),
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    assert proc.stdin and proc.stdout
    stdin = proc.stdin
    blobs: dict[str, bytes] = {}
    total = 0

    def _feed() -> None:
        # Must run concurrently with the reader below: git blocks once its
        # stdout pipe fills, and then stops draining stdin, so writing the
        # whole request list before reading anything deadlocks both ends.
        try:
            stdin.write("".join(f"{oid}\n" for _, oid in requests).encode("ascii"))
            stdin.close()
        except OSError:
            pass  # the reader hit a ceiling and killed the process

    writer = threading.Thread(target=_feed, daemon=True)
    writer.start()
    try:
        for path, _ in requests:
            header = proc.stdout.readline()
            if not header:
                raise VerifyError("TREE_INVALID", "Git returned a truncated blob response")
            fields = header.split()
            if len(fields) < 3 or fields[1] != b"blob":
                raise VerifyError("TREE_INVALID", "Git tree contains a missing or non-blob object")
            try:
                size = int(fields[2])
            except ValueError as error:
                raise VerifyError("TREE_INVALID", "Git returned a malformed blob size") from error
            # Refuse before reading: the size is known from the header, so an
            # oversized blob never has to be held to be rejected.
            if size > MAX_BLOB_BYTES:
                raise VerifyError(
                    "TREE_TOO_LARGE",
                    f"{path} is {size} bytes, above the {MAX_BLOB_BYTES} per-blob ceiling",
                )
            if total + size > MAX_TREE_BYTES:
                raise VerifyError(
                    "TREE_TOO_LARGE", f"tree content exceeds the {MAX_TREE_BYTES} byte ceiling",
                )
            content = _read_exact(proc.stdout, size)
            proc.stdout.read(1)  # the batch protocol terminates each blob with LF
            total += size
            blobs[path] = content
    finally:
        if proc.poll() is None:
            proc.kill()
        writer.join(timeout=5)
        for stream in (proc.stdin, proc.stdout, proc.stderr):
            if stream is not None and not stream.closed:
                stream.close()
        proc.wait()
    return blobs


def read_tree_file(repo: Path, tree_sha: str, path: str, *, limit: int = MAX_JSON_BYTES) -> bytes | None:
    """Read one regular-file blob of an immutable tree, or ``None`` when the tree has no such path.

    The same object-database read as ``read_tree`` (no filter or hook runs, a symlink,
    gitlink or subtree is refused by ``_parse_tree_entry``), for a caller that needs one
    file: the size is checked against ``limit`` before a byte of content is read.
    """
    listing = _git(repo, "--literal-pathspecs", "ls-tree", "-z", "--full-tree", tree_sha, "--", path)
    entries = [item for item in listing.split(b"\0") if item]
    if not entries:
        return None
    if len(entries) != 1:
        raise VerifyError("TREE_INVALID", f"Git tree lists {path} more than once")
    entry_path, object_id = _parse_tree_entry(entries[0])
    if entry_path != path:
        raise VerifyError("TREE_INVALID", f"Git tree listed {entry_path} for {path}")
    size_text = _git(repo, "cat-file", "-s", object_id).decode("ascii", errors="replace").strip()
    if not size_text.isdigit():
        raise VerifyError("TREE_INVALID", "Git returned a malformed blob size")
    if int(size_text) > limit:
        raise VerifyError("TREE_TOO_LARGE", f"{path} is {size_text} bytes, above the {limit} byte ceiling")
    content = _git(repo, "cat-file", "blob", object_id)
    if len(content) != int(size_text):
        raise VerifyError("TREE_INVALID", "Git returned a truncated blob")
    return content


def load_trusted_records(raw: bytes) -> tuple[dict[str, dict], dict[str, list[str]], set[str]]:
    """Split the trusted detailed ledger into exact, pattern, and id views.

    ``exact`` is what classification is allowed to consult: it is the same
    wildcard-inert view ``provenance_ledger.build_ledger`` uses, so a blanket
    record can never classify a path on its own.  ``patterns`` is used only for
    anchor integrity -- deciding whether a record id the public ledger *already*
    names does in fact speak about that path.  Conflating the two would let a
    blanket record silently attest new files.
    """
    document = strict_json(raw, code="TRUSTED_LEDGER_INVALID", label="trusted detailed ledger")
    if not isinstance(document.get("records"), list):
        raise VerifyError("TRUSTED_LEDGER_INVALID", "trusted detailed ledger has no records array")

    exact: dict[str, dict] = {}
    patterns: dict[str, list[str]] = {}
    ids: set[str] = set()
    for record in document["records"]:
        if not isinstance(record, dict):
            raise VerifyError("TRUSTED_LEDGER_INVALID", "trusted detailed ledger has a malformed record")
        record_id = record.get("id")
        if not isinstance(record_id, str) or not record_id:
            raise VerifyError("TRUSTED_LEDGER_INVALID", "trusted detailed ledger record has no stable id")
        if record_id in ids:
            raise VerifyError("TRUSTED_LEDGER_INVALID", f"duplicate trusted record id: {record_id}")
        ids.add(record_id)
        paths = record.get("paths")
        if not isinstance(paths, list):
            raise VerifyError("TRUSTED_LEDGER_INVALID", "trusted detailed ledger record has no paths list")
        for path in paths:
            if not isinstance(path, str) or not path:
                raise VerifyError("TRUSTED_LEDGER_INVALID", "trusted detailed ledger has a non-string path")
            patterns.setdefault(record_id, []).append(path)
            if any(character in path for character in "*?"):
                continue
            if path in exact and exact[path] is not record:
                raise VerifyError("TRUSTED_LEDGER_INVALID", f"duplicate exact trusted record for {path}")
            exact[path] = record
    return exact, patterns, ids


def _patterns_cover(path: str, patterns) -> bool:
    for pattern in patterns:
        if pattern == path or fnmatchcase(path, pattern):
            return True
        # ``tools/*`` is written as a directory blanket, not a recursive glob;
        # honour it for nested paths so anchor integrity does not report a
        # false positive on a record the authority plainly meant to cover.
        if pattern.endswith("/*") and path.startswith(pattern[:-1]):
            return True
    return False


def _record_covers(path: str, record_id: str, exact: dict[str, dict], patterns: dict[str, list[str]]) -> bool:
    if exact.get(path, {}).get("id") == record_id:
        return True
    return _patterns_cover(path, patterns.get(record_id, ()))


#: How strongly the trusted authority speaks about a path.  Only ``exact`` and
#: ``deterministic`` are authorization; the other two name *why* a path is not
#: authorized, which is what tells a maintainer which remedy applies.
BACKING_EXACT = "exact"                  # a trusted record names this path verbatim
BACKING_DETERMINISTIC = "deterministic"  # documentation/configuration/fixture/metadata by path rule
BACKING_BLANKET = "blanket"              # only a wildcard record covers it, and wildcards are inert
BACKING_NONE = "none"                    # the authority says nothing about this path


def _backing(path: str, exact: dict[str, dict], patterns: dict[str, list[str]]) -> str:
    """Classify how the trusted authority covers ``path``.

    A wildcard is deliberately *not* authorization.  ``provenance_ledger.py``
    refuses to expand one so that a new file cannot inherit an old blanket
    attestation; letting a blanket authorize replacement *content* for an
    already-listed file would reintroduce the same hole through the back door.
    """
    if path in exact:
        return BACKING_EXACT
    if _class_for(path, None)[0] != "unresolved":
        return BACKING_DETERMINISTIC
    for record_patterns in patterns.values():
        if _patterns_cover(path, record_patterns):
            return BACKING_BLANKET
    return BACKING_NONE


def load_trusted_approvals(raw: bytes) -> dict[tuple[str, str], dict]:
    """Read optional legacy exact-blob approvals for strict mode.

    Normal verification is path-authorized and does not consult this optional
    high-churn history.  The parser remains available for
    ``--require-reviewed-blobs`` so a maintainer can opt into the former
    exact-digest policy for a higher-assurance run.

    Schema -- a top-level ``reviewed_blobs`` array, sibling to ``records``::

        {"path": "src/rt/foo.c",
         "sha256": "<64 lowercase hex>",
         "classification": "<private vocabulary term>",
         "record_id": "<id of the record that justifies it>"}

    Any further keys (reviewer, date, notes) are ignored here and never
    printed, so private review metadata cannot escape through this gate.
    """
    document = strict_json(raw, code="TRUSTED_LEDGER_INVALID", label="trusted detailed ledger")
    entries = document.get("reviewed_blobs", [])
    if not isinstance(entries, list):
        raise VerifyError("TRUSTED_LEDGER_INVALID", "trusted reviewed_blobs must be a list")
    if len(entries) > MAX_REVIEWED_BLOBS:
        raise VerifyError("TRUSTED_LEDGER_INVALID", "trusted reviewed_blobs exceeds its ceiling")
    approvals: dict[tuple[str, str], dict] = {}
    for entry in entries:
        if not isinstance(entry, dict):
            raise VerifyError("TRUSTED_LEDGER_INVALID", "trusted reviewed_blobs contains a malformed entry")
        path = entry.get("path")
        if isinstance(path, str) and any(character in path for character in "*?"):
            raise VerifyError("TRUSTED_LEDGER_INVALID", "a blob approval path contains a wildcard")
        path = canonical_path(path, code="TRUSTED_LEDGER_INVALID", label="blob approval")
        digest = entry.get("sha256")
        if not isinstance(digest, str) or len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
            raise VerifyError("TRUSTED_LEDGER_INVALID", f"a blob approval for {path} has no lowercase sha256")
        if not isinstance(entry.get("record_id"), str) or not entry["record_id"]:
            raise VerifyError("TRUSTED_LEDGER_INVALID", f"a blob approval for {path} names no record")
        if not isinstance(entry.get("classification"), str) or not entry["classification"]:
            raise VerifyError("TRUSTED_LEDGER_INVALID", f"a blob approval for {path} names no classification")
        key = (path, digest)
        # Explicit semantics: one approval per (path, digest). A repeated pair
        # is ambiguous authority even when the two copies agree, so it is
        # refused rather than silently deduplicated. Several *different*
        # digests for one path remain legitimate -- approvals are a revision
        # history -- and only the exact candidate digest ever matches.
        if key in approvals:
            raise VerifyError(
                "TRUSTED_LEDGER_INVALID", f"duplicate blob approval for {path} at the same digest",
            )
        approvals[key] = entry
    return approvals


def public_class_for(path: str, private_classification: str) -> str:
    """Map a private vocabulary term to the public class, without duplicating it.

    ``_class_for`` already owns that mapping; calling it with a synthetic
    record keeps one source of truth, so an approval cannot be read under
    different rules from the record it cites.
    """
    classification, _ = _class_for(path, {"classification": private_classification, "id": None})
    return classification


WITHHELD = "<withheld: private record id>"


def _disclosable(record_id: str | None, public_ids: set[str]) -> str | None:
    """Never widen what the public tree already discloses.

    A trusted record id is public knowledge only when the candidate's own public
    ledger already names it.  Reporting any other id -- for instance the record
    covering a path the public ledger classifies deterministically -- would
    publish a private subsystem name through a CI log.
    """
    if record_id is None or record_id in public_ids:
        return record_id
    return WITHHELD


def _claim(entry: dict) -> tuple[str | None, str | None]:
    evidence = entry.get("evidence")
    record_id = evidence.get("record_id") if isinstance(evidence, dict) else None
    return entry.get("classification"), record_id if isinstance(record_id, str) else None


def _entry_map(document: object, *, code: str, label: str) -> dict[str, dict]:
    if not isinstance(document, dict) or not isinstance(document.get("entries"), list):
        raise VerifyError(code, f"{label} has no entries array")
    result: dict[str, dict] = {}
    for entry in document["entries"]:
        if not isinstance(entry, dict) or not isinstance(entry.get("path"), str) or not entry["path"]:
            raise VerifyError(code, f"{label} contains a malformed entry")
        path = canonical_path(entry["path"], code=code, label=f"{label} entry")
        if path in result:
            raise VerifyError(code, f"{label} contains duplicate path {path}")
        result[path] = entry
    return result


def _parse_json_blob(blobs: dict[str, bytes], path: str, *, code: str) -> dict:
    raw = blobs.get(path)
    if raw is None:
        raise VerifyError(code, f"tree has no {path}")
    return strict_json(raw, code=code, label=path)


def _load_policy_bytes(raw: bytes, workdir: Path, name: str, *, code: str):
    # publication_policy.load_policy uses a permissive json.loads, so the
    # duplicate-key check has to happen on the bytes here or a policy could
    # carry two values for one key and be read differently downstream.
    strict_json(raw, code=code, label=name)
    workdir.mkdir(parents=True, exist_ok=True)
    target = workdir / name
    target.write_bytes(raw)
    try:
        return load_policy(target)
    except PolicyError as error:
        raise VerifyError(code, str(error)) from error


def _path_is_within(path: Path, root: Path) -> bool:
    """Return whether a path is inside ``root`` after resolving aliases."""

    try:
        path.resolve().relative_to(root.resolve())
    except (OSError, ValueError):
        return False
    return True


def _external_input(path: Path, *, repo: Path, label: str) -> Path:
    """Require an authority/baseline input to live outside the candidate repo."""

    resolved = path.resolve()
    if _path_is_within(resolved, repo):
        raise VerifyError(
            "TRUSTED_INPUT_CANDIDATE_CONTROLLED",
            f"{label} must live outside the repository under verification",
        )
    if not resolved.is_file():
        raise VerifyError("TRUSTED_INPUT_MISSING", f"{label} is unavailable")
    return resolved


def _validate_public_baseline(
    raw: bytes,
    *,
    base_commit: str,
    base_tree: str,
    base_blobs: dict[str, bytes],
    trusted_policy,
) -> tuple[dict, dict[str, dict]]:
    """Load a public baseline and bind it to the exact trusted base.

    During the compatibility window a plain baseline is accepted only when it
    is byte-identical to the ledger blob in the trusted base tree.  An external
    release snapshot can instead use the explicit envelope below::

        {
          "kind": "public-provenance-baseline",
          "schema_version": 1,
          "binding": {"base_commit": ..., "base_tree": ...,
                      "policy_sha256": ..., "ledger_sha256": ...},
          "ledger": { ... public ledger document ... }
        }

    The detailed authority is intentionally not part of this document.  The
    baseline preserves historical public claims; path and blob authority still
    comes from the separately supplied trusted detailed ledger.
    """

    document = strict_json(raw, code="TRUSTED_BASELINE_INVALID", label="trusted public baseline")
    if "ledger" in document or "binding" in document or "kind" in document:
        if document.get("kind") != BASELINE_KIND or document.get("schema_version") != BASELINE_SCHEMA_VERSION:
            raise VerifyError(
                "TRUSTED_BASELINE_INVALID",
                "trusted public baseline envelope has an unsupported kind or schema",
            )
        binding = document.get("binding")
        ledger = document.get("ledger")
        if not isinstance(binding, dict) or not isinstance(ledger, dict):
            raise VerifyError("TRUSTED_BASELINE_INVALID", "trusted public baseline envelope is incomplete")
        expected = {
            "base_commit": base_commit,
            "base_tree": base_tree,
            "policy_sha256": trusted_policy.digest,
            "ledger_sha256": hashlib.sha256(_canonical_json_bytes(ledger)).hexdigest(),
        }
        for key, value in expected.items():
            if binding.get(key) != value:
                raise VerifyError(
                    "TRUSTED_BASELINE_BINDING",
                    f"trusted public baseline binding does not match the exact trusted {key}",
                )
        document = ledger
    else:
        expected_raw = base_blobs.get(LEDGER_PATH)
        if expected_raw is None or raw != expected_raw:
            raise VerifyError(
                "TRUSTED_BASELINE_BINDING",
                "plain trusted public baseline is not the exact ledger blob from the trusted base tree",
            )

    if is_claims_ledger(document):
        # The committed ledger carries claims only (#1673), so the base's committed blob can
        # no longer be a plain baseline: it binds no bytes. --emit-authority-baseline is the route.
        raise VerifyError(
            "TRUSTED_BASELINE_UNHASHED",
            "trusted public baseline is a claims-only ledger and binds no content; generate the "
            "baseline from the authority with --emit-authority-baseline",
        )
    errors = validate_ledger(document, require_hashes=True, require_resolved=True)
    if errors:
        raise VerifyError("TRUSTED_BASELINE_INVALID", errors[0])
    if document.get("policy_profile") not in (None, trusted_policy.name):
        raise VerifyError("TRUSTED_BASELINE_POLICY_MISMATCH", "trusted public baseline names a different policy")

    entries = _entry_map(document, code="TRUSTED_BASELINE_INVALID", label="trusted public baseline")
    expected_scope = {
        path for path in base_blobs
        if trusted_policy.resolve(path).disposition == "included"
    }
    if set(entries) != expected_scope:
        missing = sorted(expected_scope - set(entries))
        extra = sorted(set(entries) - expected_scope)
        detail = f"missing {missing[0]}" if missing else f"unexpected {extra[0]}"
        raise VerifyError(
            "TRUSTED_BASELINE_COVERAGE",
            f"trusted public baseline does not exactly cover the trusted public tree ({detail})",
        )
    for path, entry in entries.items():
        if path in CONTROL_PATHS:
            continue
        expected_hash = hashlib.sha256(base_blobs[path]).hexdigest()
        if entry.get("sha256") != expected_hash:
            raise VerifyError(
                "TRUSTED_BASELINE_CONTENT_MISMATCH",
                f"trusted public baseline hash does not match the trusted base bytes for {path}",
            )
    return document, entries


def _safe_public_claim(
    path: str, record: dict | None, *, label_set: str = PUBLIC_LABEL_SET,
    blobs: dict[str, bytes] | None = None,
) -> tuple[str, dict]:
    """Derive a public claim without copying private record descriptions.

    ``blobs`` is the tree the entry describes, for the test-file class rule's evidence.
    """

    classification, evidence = _class_for(path, record, blobs)
    if record is None or classification not in IMPLEMENTATION_CLASSES:
        return classification, dict(evidence)

    safe = {
        "source": "docs/provenance/IMPLEMENTATION_PROVENANCE.json",
        "record_id": record.get("id"),
        "evidence_tier": record.get("evidence_tier"),
    }
    label = public_label(record.get("classification"), label_set)
    if classification == "project_authored_attested":
        safe.update({
            "authorship": label,
            "upstream_attribution": None,
        })
    elif classification == "upstream_derived":
        safe.update({
            "upstream": "documented upstream family",
            # The SPDX identifier is public (it is in the file header) and the
            # publication audit checks the header against it.
            "license": record.get("upstream_license") or "see NOTICE.md",
            "modification_status": label,
        })
    elif classification == "generated_from_public_source":
        safe.update({
            "generator": "documented public-source data path",
            "source_family": "public source data",
        })
    return classification, safe


def generate_authority_baseline(
    *, repo: Path, base_rev: str, trusted_ledger: Path, workdir: Path, label_set: str = PUBLIC_LABEL_SET,
) -> bytes:
    """Build the public baseline envelope for ``base_rev`` from the trusted authority alone.

    The committed ledger on the base branch is not consulted: every path the
    base policy publishes gets the same safe public claim the verifier gives a
    newly admitted path, derived from its exact trusted record.  The result is
    bound to the base commit, tree and policy exactly like any external
    baseline, and is then checked by ``_validate_public_baseline`` on use.  A
    published path without a qualifying record makes the baseline unresolved,
    which that validation refuses.
    """

    repo = repo.resolve()
    trusted_ledger = _external_input(trusted_ledger, repo=repo, label="trusted detailed ledger")
    workdir = workdir.resolve()
    if _path_is_within(workdir, repo):
        raise VerifyError(
            "OUTPUT_CANDIDATE_CONTROLLED",
            "baseline scratch must live outside the repository under verification",
        )
    base_commit = _rev_commit(repo, base_rev)
    base_tree = _rev_tree(repo, base_commit)
    base_blobs = read_tree(repo, base_tree)
    trusted_policy = _load_policy_bytes(
        base_blobs.get(POLICY_PATH) or b"", workdir, "baseline_policy.json", code="TRUSTED_POLICY_INVALID",
    )
    exact_records, _patterns, _ids = load_trusted_records(trusted_ledger.read_bytes())

    entries: list[dict] = []
    for path in sorted(p for p in base_blobs if trusted_policy.resolve(p).disposition == "included"):
        classification, evidence = _safe_public_claim(
            path, exact_records.get(path), label_set=label_set, blobs=base_blobs,
        )
        entry = {"path": path, "classification": classification, "evidence": evidence}
        if path not in CONTROL_PATHS:
            entry["sha256"] = hashlib.sha256(base_blobs[path]).hexdigest()
        entries.append(entry)
    ledger = {
        "schema_version": 1,
        "generated_by": "tools/provenance_ledger.py",
        "policy_profile": trusted_policy.name,
        "classification_vocabulary": sorted(ALLOWED_CLASSES),
        "entries": entries,
    }
    envelope = {
        "kind": BASELINE_KIND,
        "schema_version": BASELINE_SCHEMA_VERSION,
        "binding": {
            "base_commit": base_commit,
            "base_tree": base_tree,
            "policy_sha256": trusted_policy.digest,
            "ledger_sha256": hashlib.sha256(_canonical_json_bytes(ledger)).hexdigest(),
        },
        "ledger": ledger,
    }
    return _canonical_json_bytes(envelope)


def _generate_ephemeral_ledger(
    *,
    baseline: dict,
    baseline_entries: dict[str, dict],
    base_blobs: dict[str, bytes],
    candidate_blobs: dict[str, bytes],
    trusted_policy,
    candidate_policy,
    exact_records: dict[str, dict],
) -> tuple[dict, set[str], set[str]]:
    """Generate the candidate ledger in memory from trusted inputs only."""

    trusted_scope = {
        path for path in base_blobs
        if trusted_policy.resolve(path).disposition == "included"
    }
    candidate_included = {
        path for path in candidate_blobs
        if candidate_policy.resolve(path).disposition == "included"
    }
    inherited = trusted_scope & set(candidate_blobs)
    protected = (inherited | candidate_included) & set(candidate_blobs)

    output = json.loads(json.dumps(baseline, ensure_ascii=False))
    output_entries: list[dict] = []
    for path in sorted(protected):
        if path in baseline_entries:
            entry = json.loads(json.dumps(baseline_entries[path], ensure_ascii=False))
        else:
            classification, evidence = _safe_public_claim(path, exact_records.get(path), blobs=candidate_blobs)
            entry = {"path": path, "classification": classification, "evidence": evidence}
        if path not in CONTROL_PATHS:
            entry["sha256"] = hashlib.sha256(candidate_blobs[path]).hexdigest()
        else:
            entry.pop("sha256", None)
        output_entries.append(entry)
    output["entries"] = output_entries

    # An unresolved generated claim remains visible in the temporary evidence
    # so the verdict can report the exact missing/unqualified authority.  It is
    # never treated as release evidence or allowed to produce PASS.
    errors = validate_ledger(output, require_hashes=True, require_resolved=False)
    if errors:
        raise VerifyError("GENERATED_LEDGER_INVALID", errors[0])
    if {entry["path"] for entry in output_entries} != protected:
        raise VerifyError("GENERATED_LEDGER_INVALID", "generated ledger coverage is not exact")
    return output, protected, trusted_scope


def _reconcile_refresh_audit(
    *,
    generated: dict,
    candidate_blobs: dict[str, bytes],
    base_blobs: dict[str, bytes],
    base_tree: str,
    authorized_policy_delta: dict | None,
) -> dict:
    """Accept canonical refresh audit metadata without trusting its claims.

    ``refresh-reviewed`` replaces the previous audit block and drops an old
    admission block.  Neither block grants path or content authority.  The
    generated entries and all other top-level fields must still match the
    trusted integration-time generation exactly; the audit block may only
    describe the changed, existing public paths of this candidate.  The
    pre-refresh candidate tree can be unreachable after a PR is pushed, so its
    SHA is checked for syntax only.  The verdict binds the actual candidate
    tree independently through Git blobs and content hashes.
    """

    raw = candidate_blobs.get(LEDGER_PATH)
    if raw is None:
        return generated
    try:
        declared = strict_json(raw, code="CANDIDATE_LEDGER_INVALID", label="legacy candidate ledger")
    except VerifyError:
        return generated
    if not isinstance(declared, dict):
        return generated
    refresh = declared.get("refresh")
    expected_fields = {"workflow", "trusted_tree", "candidate_tree", "refreshed_paths"}
    if authorized_policy_delta is not None:
        expected_fields |= {"policy_delta", "blessed_candidate_policy_sha256"}
    if not isinstance(refresh, dict) or set(refresh) != expected_fields:
        return generated
    if refresh["workflow"] != "refresh-reviewed" or refresh["trusted_tree"] != base_tree:
        return generated
    if authorized_policy_delta is not None:
        if refresh["policy_delta"] != authorized_policy_delta:
            return generated
        if refresh["blessed_candidate_policy_sha256"] != hashlib.sha256(
            candidate_blobs[POLICY_PATH]
        ).hexdigest():
            return generated
    candidate_tree = refresh["candidate_tree"]
    if not isinstance(candidate_tree, str) or re.fullmatch(r"[0-9a-f]{40}", candidate_tree) is None:
        return generated

    changed = sorted(
        path for path in set(base_blobs) | set(candidate_blobs)
        if path not in CONTROL_PATHS | {POLICY_PATH}
        and base_blobs.get(path) != candidate_blobs.get(path)
    )
    if not changed or any(path not in base_blobs or path not in candidate_blobs for path in changed):
        return generated
    if not set(changed) <= {entry["path"] for entry in generated["entries"]}:
        return generated
    if refresh["refreshed_paths"] != changed:
        return generated

    expected_claims = dict(generated)
    declared_claims = dict(declared)
    for document in (expected_claims, declared_claims):
        document.pop("refresh", None)
        document.pop("admission", None)
    if declared_claims != expected_claims:
        return generated

    reconciled = dict(generated)
    reconciled.pop("admission", None)
    reconciled["refresh"] = refresh
    if _canonical_json_bytes(reconciled) != raw:
        return generated
    return reconciled


def _generate_ephemeral_export(
    *,
    candidate_blobs: dict[str, bytes],
    candidate_policy,
    ledger_bytes: bytes,
) -> dict:
    """Build the export from candidate bytes and the newly generated ledger.

    While candidates still commit the legacy ledger, ``policy_sync.py`` counts
    that file and excludes only the self-referential export. The current
    generated ledger replaces the candidate's old ledger in the digest input,
    so the export reaches its fixed point in this invocation. The commit tree
    is reported separately in the verdict; it is not embedded in this
    self-referential control output.
    """

    files = sorted(
        (path, ledger_bytes if path == LEDGER_PATH else raw)
        for path, raw in candidate_blobs.items()
    )
    legacy_ledger_present = LEDGER_PATH in candidate_blobs
    return _build_export_document(
        candidate_policy,
        files,
        provenance_ledger=ledger_bytes,
        manifest=candidate_blobs.get(MANIFEST_PATH),
        exclude_generated_controls=not legacy_ledger_present,
    )


def _legacy_export_findings(
    candidate_blobs: dict[str, bytes],
    generated_export: dict,
) -> list[Finding]:
    """Compare a legacy candidate export without using it as an input."""

    raw = candidate_blobs.get(EXPORT_PATH)
    if raw is None:
        return []
    try:
        declared = strict_json(raw, code="EXPORT_UNREADABLE", label="legacy public export")
    except VerifyError as error:
        return [Finding(error.code, EXPORT_PATH, str(error))]
    return _export_field_findings(declared, generated_export, label="legacy export")


def _export_field_findings(declared: dict, generated: dict, *, label: str) -> list[Finding]:
    """Compare a declared export against the recomputed one, field for field.

    A tree-derived field may be absent from the committed control -- that is the
    shape this repository now commits, so that an unrelated merge cannot rewrite
    the line and conflict with an open pull request.  Absence is not trust: the
    value is recomputed here from the candidate tree and the policy, and a
    declared value that disagrees is refused exactly like any other field.  Every
    other field, and any field the recomputation does not produce, stays required.

    ``policy_sha256`` may be absent on the same terms, but only from a control
    whose ``tree_derived_fields`` names it.  It is recomputed from the
    candidate's own policy blob, whose bytes this verifier has already bound to
    the trusted base policy or to the maintainer's policy-delta authority, so the
    committed copy was a staleness check and never a trust anchor.  Two
    committed shapes are accepted, whichever one the generator writes:

    * the list without the digest, and the digest declared -- it is compared;
    * the list naming the digest, and the digest omitted (or declared, and then
      compared).

    The list itself is descriptive, so either accepted value matches either
    generator.  The list without the digest and no declared digest is the shape
    of neither generator, and is refused naming the refresh.
    """
    declared_list = declared.get("tree_derived_fields")
    digest_recomputed = declared_list == list(_TREE_DERIVED_WITH_POLICY_DIGEST)
    accepted_shape = digest_recomputed or (
        declared_list == list(_TREE_DERIVED_WITHOUT_POLICY_DIGEST) and _POLICY_DIGEST_FIELD in declared
    )
    accepted_lists = (list(_TREE_DERIVED_WITH_POLICY_DIGEST), list(_TREE_DERIVED_WITHOUT_POLICY_DIGEST))
    findings: list[Finding] = []
    for field in sorted(set(generated) | set(declared)):
        if field in EXPORT_ADVISORY_FIELDS:
            continue
        if field not in declared:
            if field in _EXPORT_TREE_DERIVED_FIELDS:
                continue
            if field == _POLICY_DIGEST_FIELD and digest_recomputed:
                continue
            detail = f"{label} omits the required field {field!r}"
            if field == _POLICY_DIGEST_FIELD:
                detail += (
                    "; only a control whose tree_derived_fields names it may omit it. "
                    "Regenerate it with make contrib-refresh (mingw32-make on Windows) or "
                    "python tools/regen_all.py"
                )
            findings.append(Finding("EXPORT_FIELD_MISMATCH", EXPORT_PATH, detail))
        elif field not in generated:
            findings.append(Finding(
                "EXPORT_FIELD_MISMATCH", EXPORT_PATH,
                f"{label} declares {field!r}, which the recomputation does not produce",
            ))
        elif declared[field] != generated[field]:
            if field == "tree_derived_fields" and accepted_shape and generated[field] in accepted_lists:
                continue
            detail = (
                f"{label} field {field!r} does not match the trusted recomputation "
                "from the candidate tree and the canonical policy"
            )
            if field == "tree_derived_fields" and declared[field] == list(_TREE_DERIVED_WITHOUT_POLICY_DIGEST):
                detail += (
                    "; a control whose list does not name policy_sha256 must declare it. "
                    "Regenerate it with make contrib-refresh (mingw32-make on Windows) or "
                    "python tools/regen_all.py"
                )
            findings.append(Finding("EXPORT_FIELD_MISMATCH", EXPORT_PATH, detail))
    return findings


def _excluded_by_both(path: str, trusted_policy: Policy, candidate_policy: Policy) -> bool:
    """True when the trusted and the candidate policy both keep ``path`` out of scope."""
    return (
        trusted_policy.resolve(path).disposition == "excluded"
        and candidate_policy.resolve(path).disposition == "excluded"
    )


def _case_collision_findings(candidate_blobs: dict[str, bytes], base_blobs: dict[str, bytes]) -> list[Finding]:
    """A new path that equals another candidate path under NFC case folding.

    Two such paths are one file on a case-insensitive file system, so publishing the second
    would silently replace or shadow the first on a contributor's or user's machine.
    """
    folded: dict[str, list[str]] = {}
    for path in candidate_blobs:
        folded.setdefault(unicodedata.normalize("NFC", path).casefold(), []).append(path)
    findings = []
    for path in sorted(set(candidate_blobs) - set(base_blobs)):
        group = folded[unicodedata.normalize("NFC", path).casefold()]
        if len(group) > 1:
            findings.append(Finding(
                "PATH_CASE_COLLISION", path,
                f"collides with {sorted(other for other in group if other != path)} under case and "
                "Unicode folding; they would be one file on a case-insensitive file system",
            ))
    return findings


#: The import manifest every vendored directory carries (AGENTS.md Section 4): a table whose
#: rows name each file, its kind ("imported byte-identical", "imported + LOCAL DELTA", ...) and
#: the upstream Git blob id and/or SHA-256 of the imported bytes.
VENDOR_MANIFEST_NAME = "PROVENANCE.md"
_MANIFEST_FILE_CELL = re.compile(r"`([^`]+)`")
_GIT_BLOB_ID = re.compile(r"[0-9a-f]{40}")
_SHA256_HEX = re.compile(r"[0-9a-f]{64}")


def _manifest_rows(raw: bytes) -> list[dict[str, str]] | None:
    """The rows of every ``| File | ... | Kind | ...`` table in a manifest, keyed by lower-case header.

    ``None`` when the manifest is not UTF-8 text. Tables without a Kind column (for example an
    asset list or a table of local changes) declare no import kind and are skipped.
    """
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError:
        return None
    rows: list[dict[str, str]] = []
    header: list[str] | None = None
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped.startswith("|"):
            header = None
            continue
        cells = [cell.strip() for cell in stripped.strip("|").split("|")]
        if cells and cells[0] == "File":
            lowered = [cell.lower() for cell in cells]
            header = lowered if "kind" in lowered else None
            continue
        if header is None or all(set(cell) <= set("-: ") for cell in cells):
            continue
        rows.append(dict(zip(header, cells, strict=False)))
    return rows


def _manifest_row_path(manifest: str, cell: str) -> str | None:
    """The repository path a row's File cell names, relative to its manifest, or ``None``."""
    match = _MANIFEST_FILE_CELL.fullmatch(cell.strip())
    if match is None or match.group(1).startswith("/"):
        return None
    directory = manifest.rsplit("/", 1)[0] if "/" in manifest else ""
    resolved = posixpath.normpath(posixpath.join(directory, match.group(1)))
    return None if resolved == ".." or resolved.startswith("../") else resolved


def _is_byte_identical_kind(kind: str) -> bool:
    return kind.strip().lower().startswith("imported byte-identical")


def _vendored_change_approver(trusted_raw: bytes, exact_records: dict[str, dict]):
    """``approved(path, data)``: whether the trusted ledger approves these exact bytes of ``path``.

    The approval is a ``reviewed_blobs`` entry (see :func:`load_trusted_approvals`) for the
    path at the SHA-256 of ``data`` that cites the path's own exact record. The approvals are
    read only when a manifest change needs one, so a run that changes no landed import never
    depends on them.
    """
    loaded: list[dict[tuple[str, str], dict]] = []

    def approved(path: str, data: bytes) -> bool:
        if not loaded:
            loaded.append(load_trusted_approvals(trusted_raw))
        approval = loaded[0].get((path, hashlib.sha256(data).hexdigest()))
        record = exact_records.get(path)
        return approval is not None and record is not None and approval["record_id"] == record.get("id")

    return approved


def _vendored_manifest_findings(
    candidate_blobs: dict[str, bytes],
    base_blobs: dict[str, bytes],
    *,
    change_approved=None,
) -> list[Finding]:
    """A file a manifest declares imported byte-identical must still carry the recorded upstream bytes.

    Where the hash is the claim, it stays bound for as long as the manifest says so, before and
    after the file lands: every "imported byte-identical" row must name a file whose Git blob id
    and/or SHA-256 equals the recorded value, and must carry at least one of them. A row the base
    declares byte-identical may stop being so only explicitly: its file leaves the tree, or the
    candidate's manifest re-labels the row as a LOCAL DELTA. Dropping or re-wording the row is a
    finding, so a formatter, hook or hand edit cannot drift an import silently.

    The candidate's manifest is not authority over a landed import. A row byte-identical in
    both the base and the candidate must keep the base row's cells and headers (its blob ID,
    SHA-256 and the upstream revision its header names), or rewriting the file and its hash
    together would pass. A row that moves from byte-identical to LOCAL DELTA changes the
    import's claim. Both need a maintainer: ``change_approved(path, data)`` (from
    :func:`_vendored_change_approver`) must approve the candidate's exact bytes, else the
    finding stays fatal with ``maintainer_action``.
    """
    findings: list[Finding] = []
    candidate_rows: dict[str, list[dict[str, str]]] = {}
    for manifest in sorted(candidate_blobs):
        if posixpath.basename(manifest) != VENDOR_MANIFEST_NAME:
            continue
        rows = _manifest_rows(candidate_blobs[manifest])
        if rows is None:
            findings.append(Finding(
                "VENDORED_MANIFEST_UNREADABLE", manifest,
                "the import manifest is not UTF-8 text, so its byte-identical declarations cannot be checked",
            ))
            continue
        candidate_rows[manifest] = rows
        for row in rows:
            if not _is_byte_identical_kind(row.get("kind", "")):
                continue
            path = _manifest_row_path(manifest, row.get("file", ""))
            if path is None or path not in candidate_blobs:
                findings.append(Finding(
                    "VENDORED_FILE_MISSING", manifest,
                    f"declares {row.get('file', '')!r} imported byte-identical, but the candidate tree "
                    "carries no such file",
                ))
                continue
            data = candidate_blobs[path]
            actual = {
                "blob": hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest(),
                "sha256": hashlib.sha256(data).hexdigest(),
            }
            checked = 0
            for column, value in row.items():
                value = value.strip().strip("`")
                if "blob" in column and _GIT_BLOB_ID.fullmatch(value):
                    kind = "blob"
                elif "sha" in column and "256" in column and _SHA256_HEX.fullmatch(value):
                    kind = "sha256"
                else:
                    continue
                checked += 1
                if actual[kind] != value:
                    findings.append(Finding(
                        "VENDORED_BYTES_DRIFT", path,
                        f"{manifest} declares this file imported byte-identical with {column} {value}, but "
                        f"its bytes give {actual[kind]}; restore the upstream bytes, or record the change "
                        "as a LOCAL DELTA in the manifest",
                    ))
            if not checked:
                findings.append(Finding(
                    "VENDORED_ROW_UNVERIFIABLE", path,
                    f"{manifest} declares this file imported byte-identical without an upstream Git blob id "
                    "or SHA-256 to check it against",
                ))
    for manifest in sorted(base_blobs):
        if posixpath.basename(manifest) != VENDOR_MANIFEST_NAME:
            continue
        for row in _manifest_rows(base_blobs[manifest]) or []:
            path = _manifest_row_path(manifest, row.get("file", ""))
            if not _is_byte_identical_kind(row.get("kind", "")) or path is None or path not in candidate_blobs:
                continue
            matches = [
                candidate for candidate in candidate_rows.get(manifest, [])
                if _manifest_row_path(manifest, candidate.get("file", "")) == path
            ]
            kinds = [candidate.get("kind", "") for candidate in matches]
            identical = [candidate for candidate in matches if _is_byte_identical_kind(candidate.get("kind", ""))]
            relabelled = not identical and any("local delta" in kind.lower() for kind in kinds)
            repinned = bool(identical) and all(candidate != row for candidate in identical)
            if (repinned or relabelled) and not (
                change_approved is not None and change_approved(path, candidate_blobs[path])
            ):
                if repinned:
                    findings.append(Finding(
                        "VENDORED_ROW_REPINNED", path,
                        f"the base {manifest} pins this byte-identical import; the candidate changes its row "
                        "(blob ID, SHA-256 or the upstream revision in its header), and the manifest cannot "
                        "approve its own new pin: a maintainer approves the new bytes in the trusted ledger",
                        maintainer_action=True,
                    ))
                else:
                    findings.append(Finding(
                        "VENDORED_ROW_LOCAL_DELTA", path,
                        f"the base {manifest} declares this file imported byte-identical; the candidate records "
                        "it as a LOCAL DELTA, which changes its origin claim: a maintainer approves the new "
                        "bytes in the trusted ledger",
                        maintainer_action=True,
                    ))
            if not kinds:
                findings.append(Finding(
                    "VENDORED_ROW_REMOVED", path,
                    f"the base {manifest} declares this file imported byte-identical; the candidate keeps the "
                    "file but no longer lists it, so a change to it would go unrecorded",
                ))
            elif not any(_is_byte_identical_kind(kind) or "local delta" in kind.lower() for kind in kinds):
                findings.append(Finding(
                    "VENDORED_ROW_RECLASSIFIED", path,
                    f"the base {manifest} declares this file imported byte-identical; it may stop being so "
                    f"only as a LOCAL DELTA, but the candidate labels it {kinds[0]!r}",
                ))
    return findings


def _ephemeral_verdict_findings(
    *,
    candidate_commit: str,
    base_commit: str,
    candidate_blobs: dict[str, bytes],
    base_blobs: dict[str, bytes],
    candidate_policy,
    trusted_policy,
    candidate_policy_matches_trusted: bool,
    authorized_policy_delta: dict | None,
    trusted_scope: set[str],
    protected: set[str],
    baseline_entries: dict[str, dict],
    exact_records: dict[str, dict],
    record_patterns: dict[str, list[str]],
    approvals: dict[tuple[str, str], dict],
    require_exact_blob_approvals: bool,
    generated_ledger_bytes: bytes,
    generated_export: dict,
    vendored_change_approved=None,
) -> tuple[list[Finding], list[dict], list[dict], list[dict]]:
    """Apply the finding vocabulary to the trusted generated state.

    Path authority is the normal policy.  Exact blob approvals are retained as
    an explicit opt-in for higher-assurance callers and compatibility tests.
    """

    findings: list[Finding] = []
    debt: list[dict] = []
    blob_approved: list[dict] = []
    blob_unapproved: list[dict] = []

    if not candidate_policy_matches_trusted:
        findings.append(Finding(
            "POLICY_SUBSTITUTION", POLICY_PATH,
            "candidate publication policy differs from the trusted base; an external blessed policy "
            "and policy-delta authority are required for an intentional change",
        ))
    findings.extend(_policy_findings(
        candidate_policy,
        trusted_policy,
        authorized_delta=authorized_policy_delta,
    ))
    findings.extend(_declared_path_findings(
        candidate_blobs, base_blobs, candidate_policy, trusted_policy,
        materialized_outside=CONTROL_PATHS,
    ))
    findings.extend(_ci_findings(candidate_blobs, base_blobs))

    candidate_included = {
        path for path in candidate_blobs
        if candidate_policy.resolve(path).disposition == "included"
    }
    inherited = trusted_scope & set(candidate_blobs)
    for path in sorted(inherited - candidate_included):
        findings.append(Finding(
            "TRUSTED_SCOPE_VIOLATION", path,
            "the path is protected in the trusted base universe and still exists in the candidate tree, "
            "but the candidate policy no longer includes it; publication scope may widen, never narrow",
        ))
    for path in sorted(set(candidate_blobs) - set(base_blobs) - candidate_included):
        if not _admission_requires_implementation(path):
            continue
        # Out of scope only while both policies exclude it: a candidate that drops the
        # trusted exclusion (even with an approved exclude_removed) must not leave a new
        # implementation path unclassified and unverified.
        if _excluded_by_both(path, trusted_policy, candidate_policy):
            continue
        findings.append(Finding(
            "TRUSTED_SCOPE_VIOLATION", path,
            "new implementation-bearing path is neither included by the candidate policy nor excluded "
            "by both the trusted and the candidate policy, so it would enter the tree unverified",
            maintainer_action=True,
        ))
    findings.extend(_case_collision_findings(candidate_blobs, base_blobs))
    findings.extend(_vendored_manifest_findings(
        candidate_blobs, base_blobs, change_approved=vendored_change_approved,
    ))

    legacy_entries: dict[str, dict] | None = None
    legacy_raw = candidate_blobs.get(LEDGER_PATH)
    # A claims-only committed ledger (#1673) must equal the claims form of the hashed
    # ledger generated here, byte for byte; content is bound by that generation.
    claims_form = False
    if legacy_raw is not None:
        try:
            legacy_document = strict_json(legacy_raw, code="CANDIDATE_LEDGER_INVALID", label="legacy candidate ledger")
            legacy_entries = _entry_map(
                legacy_document, code="CANDIDATE_LEDGER_INVALID", label="legacy candidate ledger"
            )
            claims_form = is_claims_ledger(legacy_document)
            for error in validate_ledger(legacy_document, require_hashes=True, require_resolved=True):
                findings.append(Finding("LEDGER_SCHEMA", LEDGER_PATH, error))
        except VerifyError as error:
            findings.append(Finding(error.code, LEDGER_PATH, str(error)))
        expected_ledger_bytes = generated_ledger_bytes
        if claims_form:
            expected_ledger_bytes = _canonical_json_bytes(claims_ledger(json.loads(generated_ledger_bytes)))
        if legacy_raw != expected_ledger_bytes:
            findings.append(Finding(
                "LEGACY_CONTROL_MISMATCH", LEDGER_PATH,
                "candidate carries legacy ledger bytes different from the trusted integration-time output; "
                "the legacy file is compatibility data only",
            ))

    findings.extend(_legacy_export_findings(candidate_blobs, generated_export))

    # The claim each protected path is judged under.  A committed ledger must equal the
    # generated one (LEGACY_CONTROL_MISMATCH above), so its claims are the generated claims
    # whenever it is accepted.  Without one, the generated ledger is the only statement of
    # them: the claim, content and debt checks below run on it all the same, so deleting
    # the committed ledger cannot pass a change a present ledger would fail.
    generated_entries = _entry_map(
        json.loads(generated_ledger_bytes), code="GENERATED_LEDGER_INVALID", label="generated ledger",
    )
    claim_entries = legacy_entries if legacy_entries is not None else generated_entries
    # As in verify(): a trusted record id is reported only when the public ledger names it.
    public_record_ids = {
        record_id for record_id in (_claim(entry)[1] for entry in claim_entries.values())
        if record_id is not None
    }

    if legacy_entries is not None:
        for path in sorted(protected - set(legacy_entries)):
            findings.append(Finding("LEDGER_COVERAGE", path, "protected path has no legacy ledger entry"))
        for path in sorted(set(legacy_entries) - protected):
            findings.append(Finding(
                "LEDGER_COVERAGE", path,
                "legacy ledger entry does not correspond to a protected candidate path",
            ))

    for path in sorted(protected):
        expected_class, expected_evidence = _class_for(path, exact_records.get(path))
        expected_record = expected_evidence.get("record_id")
        base_entry = baseline_entries.get(path)
        base_claim = _claim(base_entry) if base_entry is not None else None
        content_frozen = path in base_blobs and base_blobs[path] == candidate_blobs[path]
        is_new = path not in base_blobs

        record_finding = _exact_record_finding_for_change(
            path,
            base_blobs=base_blobs,
            candidate_blobs=candidate_blobs,
            exact_records=exact_records,
        )
        if record_finding == "TRUSTED_PATH_MISSING":
            findings.append(Finding(
                record_finding, path,
                "trusted detailed authority has no exact path-specific record for this added or changed "
                "executable/security-sensitive path",
                maintainer_action=True,
            ))
        elif record_finding == "TRUSTED_PATH_UNQUALIFIED":
            findings.append(Finding(
                record_finding, path,
                "the exact trusted record for this added or changed executable/security-sensitive path "
                "is not implementation-grade",
                maintainer_action=True,
            ))
        elif record_finding == "TEST_RULE_REFUSED":
            findings.append(Finding(
                record_finding, path,
                "this test was published under the test-file class rule with no exact trusted record, and "
                f"the rule no longer admits it at this head ({rule_refusal_for_test_file(path, candidate_blobs)}); "
                "it needs a record, or the change that made the rule refuse it must go",
                maintainer_action=True,
            ))

        # Optional exact-blob authorization is independent of the candidate
        # ledger.  It is deliberately disabled for the normal path-authorized
        # merge policy; a caller that needs the former higher-assurance policy
        # opts in explicitly.
        blob_gate = (
            not content_frozen
            and (
                expected_class in IMPLEMENTATION_CLASSES
                or _admission_requires_implementation(path)
            )
        )
        if require_exact_blob_approvals and blob_gate:
            digest = hashlib.sha256(candidate_blobs[path]).hexdigest()
            approval = approvals.get((path, digest))
            reason = (
                "new executable/security-sensitive path" if is_new
                else "executable/security-sensitive bytes changed"
            )
            if approval is None:
                findings.append(Finding(
                    "BLOB_UNAPPROVED", path,
                    f"{reason}: the trusted authority has no reviewed-blob approval for this exact content "
                    f"(sha256 {digest}); path coverage is not content approval",
                ))
                blob_unapproved.append({"path": path, "sha256": digest, "reason": reason})
            else:
                approved_class = public_class_for(path, approval["classification"])
                if approval["record_id"] != expected_record:
                    findings.append(Finding(
                        "BLOB_APPROVAL_RECORD_MISMATCH", path,
                        "the blob approval cites a record that is not the exact record covering this path",
                    ))
                elif approved_class != expected_class:
                    findings.append(Finding(
                        "BLOB_APPROVAL_CLASS_MISMATCH", path,
                        f"the blob approval authorizes classification {approved_class!r}, but trusted "
                        f"derivation is {expected_class!r}",
                    ))
                else:
                    blob_approved.append({"path": path, "sha256": digest})

        if path not in claim_entries:
            continue
        entry = claim_entries[path]
        classification, record_id = _claim(entry)
        if legacy_entries is not None and path not in CONTROL_PATHS and not claims_form:
            actual = hashlib.sha256(candidate_blobs[path]).hexdigest()
            if entry.get("sha256") != actual:
                findings.append(Finding(
                    "CONTENT_MISMATCH", path,
                    "ledger hash does not match the candidate bytes under review",
                ))

        if record_id is not None and not _record_covers(path, record_id, exact_records, record_patterns):
            findings.append(Finding(
                "TRUSTED_RECORD_UNRESOLVED", path,
                "the record id this entry names is not resolvable to trusted authority covering this path; "
                "the attestation is unbacked",
            ))

        if (
            base_entry is not None
            and base_entry.get("classification") in IMPLEMENTATION_CLASSES
            and classification not in IMPLEMENTATION_CLASSES
            and expected_class in IMPLEMENTATION_CLASSES
        ):
            findings.append(Finding(
                "CLASSIFICATION_DOWNGRADE", path,
                f"the trusted base ledger classifies this path {base_entry['classification']!r}, which is "
                f"content-gated; the candidate reclassifies it {classification!r}, which is not",
            ))

        claim = (classification, record_id)
        agrees = claim == (expected_class, expected_record) and expected_class != "unresolved"
        claim_frozen = base_claim == claim
        if agrees:
            continue
        if not claim_frozen:
            findings.append(Finding(
                "CLAIM_UNBACKED", path,
                "restated or new legacy provenance claim does not match trusted derivation",
            ))
        elif not content_frozen:
            findings.append(Finding(
                "CONTENT_UNATTESTED", path,
                "content changed under an inherited provenance claim that trusted authority does not support",
            ))
        else:
            debt.append({
                "path": path,
                "claimed": classification,
                "claimed_record_id": record_id,
                "trusted": expected_class,
                "trusted_record_id": _disclosable(expected_record, public_record_ids),
                "backing": _backing(path, exact_records, record_patterns),
            })
    return findings, debt, blob_approved, blob_unapproved


@dataclass(frozen=True)
class EphemeralControls:
    """The canonical control bytes and validated context used to produce them."""

    base_commit: str
    base_tree: str
    candidate_tree: str
    candidate_blobs: dict[str, bytes]
    base_blobs: dict[str, bytes]
    trusted_raw: bytes
    baseline_bytes: bytes
    candidate_policy_raw: bytes
    exact_records: dict[str, dict]
    record_patterns: dict[str, list[str]]
    record_ids: set[str]
    approvals: dict[tuple[str, str], dict]
    trusted_policy: object
    candidate_policy: object
    candidate_policy_matches_trusted: bool
    policy_delta: dict | None
    baseline_entries: dict[str, dict]
    protected: set[str]
    trusted_scope: set[str]
    generated_ledger: dict
    generated_ledger_bytes: bytes
    committed_ledger_bytes: bytes
    generated_export: dict
    generated_export_bytes: bytes
    #: The paths the test-file class rule took out of the profile change: added, then removed.
    rule_test_added: tuple[str, ...] = ()
    rule_test_removed: tuple[str, ...] = ()


@dataclass(frozen=True)
class RuleTestSplit:
    """A profile change with the test files the test-file class rule admits taken out."""

    added: tuple[str, ...]
    removed: tuple[str, ...]
    #: The candidate profile with those paths as the base had them; ``None`` when that equals the base.
    residual_policy_bytes: bytes | None


def rule_test_split(
    *,
    base_policy_bytes: bytes,
    candidate_policy_bytes: bytes,
    base_blobs: dict[str, bytes],
    candidate_blobs: dict[str, bytes],
    trusted_policy,
    candidate_policy,
) -> RuleTestSplit:
    """Apply the trusted class rules (test files, documentation pages) to one profile change
    (``split_rule_test_files``).

    A profile that is not in canonical form gets no split, so its whole change still needs an
    authority (and the authority's own check then names the form).
    """
    none = RuleTestSplit((), (), candidate_policy_bytes if candidate_policy_bytes != base_policy_bytes else None)
    try:
        baseline_document = json.loads(base_policy_bytes.decode("utf-8"))
        candidate_document = json.loads(candidate_policy_bytes.decode("utf-8"))
        if not isinstance(baseline_document, dict) or not isinstance(candidate_document, dict):
            return none
        if canonical_profile_bytes(candidate_document) != candidate_policy_bytes:
            return none
        residual, added, removed = split_rule_test_files(
            baseline_document, candidate_document,
            base_blobs=base_blobs, candidate_blobs=candidate_blobs,
            base_disposition=lambda path: trusted_policy.resolve(path).disposition,
            candidate_disposition=lambda path: candidate_policy.resolve(path).disposition,
        )
        residual_bytes = canonical_profile_bytes(residual)
        baseline_canonical = canonical_profile_bytes(baseline_document)
    except (UnicodeDecodeError, json.JSONDecodeError, ValueError, AttributeError, TypeError):
        return none
    if not added and not removed:
        return none
    return RuleTestSplit(
        tuple(added), tuple(removed),
        None if residual_bytes in (base_policy_bytes, baseline_canonical) else residual_bytes,
    )


def _full_policy_delta(base_policy_bytes: bytes, candidate_policy_bytes: bytes) -> dict:
    """The whole profile change in the normalized V1/V2 shape the downstream checks read."""
    delta = _classify_policy_delta(
        json.loads(base_policy_bytes.decode("utf-8")), json.loads(candidate_policy_bytes.decode("utf-8")),
    )
    return dict(sorted(delta.items()))


def generate_ephemeral_controls(
    *,
    repo: Path,
    candidate_tree: str,
    base_rev: str,
    trusted_ledger: Path,
    trusted_baseline: Path,
    workdir: Path,
    trusted_candidate_policy: Path | None = None,
    policy_delta_authority: Path | None = None,
    require_exact_blob_approvals: bool = False,
    label_set: str | None = None,
) -> EphemeralControls:
    """Generate the hosted attestation controls from an exact candidate tree.

    Local refresh and hosted attestation both call this function. Candidate
    controls are replaced from the trusted base ledger and the external detailed
    authority; the candidate ledger and export are never trust inputs.

    ``label_set`` names the public label set to generate (``PUBLIC_LABEL_SETS``
    in ``provenance_ledger``); a producer passes the emitted set. Left ``None``,
    as the verifier leaves it, the set is the one the candidate's committed
    ledger uses. That choice only selects which trusted derivation of the label
    text is generated: every label still comes from the entry's exact trusted
    record, and the claim and record id are the same in every set.
    """

    repo = repo.resolve()
    trusted_ledger = _external_input(trusted_ledger, repo=repo, label="trusted detailed ledger")
    baseline_file = _external_input(trusted_baseline, repo=repo, label="trusted public baseline")
    blessed_policy_file: Path | None = None
    policy_delta_authority_file: Path | None = None
    policy_delta_raw: bytes | None = None
    if policy_delta_authority is not None:
        policy_delta_authority_file = _external_input(
            policy_delta_authority, repo=repo, label="policy delta authority",
        )
        policy_delta_raw = policy_delta_authority_file.read_bytes()
    if trusted_candidate_policy is not None:
        blessed_policy_file = _external_input(
            trusted_candidate_policy, repo=repo, label="trusted candidate policy",
        )
    # A V3 authority (#1673) or a V4 authority (claims-bound) derives the candidate profile from
    # the base and the approved change; V1 and V2 bind a separately blessed copy of it.
    v3_authority = policy_delta_raw is not None and is_derived_policy_delta(policy_delta_raw)
    if policy_delta_raw is None and blessed_policy_file is not None:
        raise VerifyError(
            "POLICY_DELTA_ARGUMENT_REQUIRED",
            "--trusted-candidate-policy needs --policy-delta-authority",
        )
    if v3_authority and blessed_policy_file is not None:
        raise VerifyError(
            "POLICY_DELTA_ARGUMENT_REQUIRED",
            "a V3 or V4 policy delta authority derives the candidate profile; pass no --trusted-candidate-policy",
        )
    if policy_delta_raw is not None and not v3_authority and blessed_policy_file is None:
        raise VerifyError(
            "POLICY_DELTA_ARGUMENT_REQUIRED",
            "a V1 or V2 policy delta authority needs --trusted-candidate-policy",
        )
    workdir = workdir.resolve()
    if _path_is_within(workdir, repo):
        raise VerifyError(
            "OUTPUT_CANDIDATE_CONTROLLED",
            "ephemeral provenance scratch must live outside the repository under verification",
        )
    workdir.mkdir(parents=True, exist_ok=True)
    trusted_inputs = {trusted_ledger.resolve(), baseline_file.resolve()}
    if blessed_policy_file is not None:
        trusted_inputs.add(blessed_policy_file.resolve())
    if policy_delta_authority_file is not None:
        trusted_inputs.add(policy_delta_authority_file.resolve())
    generated_targets = {
        (workdir / LEDGER_OUTPUT_NAME).resolve(),
        (workdir / HASHED_LEDGER_OUTPUT_NAME).resolve(),
        (workdir / "PUBLIC_EXPORT.json").resolve(),
        (workdir / "inputs" / "trusted_policy.json").resolve(),
        (workdir / "inputs" / "candidate_policy.json").resolve(),
        (workdir / "inputs" / "blessed_candidate_policy.json").resolve(),
    }
    collisions = sorted(trusted_inputs & generated_targets, key=str)
    if collisions:
        raise VerifyError(
            "OUTPUT_TRUSTED_INPUT_COLLISION",
            "ephemeral output would overwrite trusted input: " + str(collisions[0]),
        )

    base_commit = _rev_commit(repo, base_rev)
    base_tree = _rev_tree(repo, base_commit)
    candidate_tree = _rev_tree(repo, candidate_tree)
    candidate_blobs = read_tree(repo, candidate_tree)
    base_blobs = read_tree(repo, base_tree)

    trusted_raw = trusted_ledger.read_bytes()
    exact_records, record_patterns, record_ids = load_trusted_records(trusted_raw)
    approvals = load_trusted_approvals(trusted_raw) if require_exact_blob_approvals else {}
    for (approved_path, _digest), reviewed_approval in approvals.items():
        if reviewed_approval["record_id"] not in record_ids:
            raise VerifyError(
                "TRUSTED_LEDGER_INVALID",
                f"a blob approval for {approved_path} cites a record that does not exist",
            )

    base_policy_bytes = base_blobs.get(POLICY_PATH) or b""
    trusted_policy = _load_policy_bytes(
        base_policy_bytes, workdir / "inputs", "trusted_policy.json", code="TRUSTED_POLICY_INVALID",
    )
    candidate_policy_raw = candidate_blobs.get(POLICY_PATH)
    if candidate_policy_raw is None:
        raise VerifyError("CANDIDATE_POLICY_MISSING", f"candidate tree has no {POLICY_PATH}")
    candidate_policy = _load_policy_bytes(
        candidate_policy_raw, workdir / "inputs", "candidate_policy.json", code="CANDIDATE_POLICY_INVALID",
    )
    candidate_policy_matches_trusted = candidate_policy_raw == base_policy_bytes
    policy_delta: dict | None = None
    # The trusted class rules take the test files and documentation pages they admit out of the
    # profile change before any authority is consulted; a V1/V2 authority binds the whole blessed
    # profile, so it gets no split.
    split = RuleTestSplit((), (), None)
    if not candidate_policy_matches_trusted and blessed_policy_file is None:
        split = rule_test_split(
            base_policy_bytes=base_policy_bytes, candidate_policy_bytes=candidate_policy_raw,
            base_blobs=base_blobs, candidate_blobs=candidate_blobs,
            trusted_policy=trusted_policy, candidate_policy=candidate_policy,
        )

    def check_rule_added() -> None:
        try:
            _check_derived_delta_preconditions(
                {"include_added": [{"path": path} for path in split.added], "exclude_removed": []},
                base_blobs=base_blobs, candidate_blobs=candidate_blobs, candidate_policy=candidate_policy,
            )
        except RefreshError as error:
            raise VerifyError(error.code, str(error)) from error

    if blessed_policy_file is not None:
        delta_policy_bytes = blessed_policy_file.read_bytes()
        if delta_policy_bytes == base_policy_bytes:
            raise VerifyError(
                "POLICY_DELTA_EMPTY",
                "blessed candidate policy equals the trusted base policy; omit policy-delta inputs when unchanged",
            )
        if candidate_policy_raw != delta_policy_bytes:
            raise VerifyError(
                "CANDIDATE_POLICY_MISMATCH",
                "candidate publication policy does not match the externally blessed candidate policy",
            )
        candidate_policy = _load_policy_bytes(
            delta_policy_bytes,
            workdir / "inputs",
            "blessed_candidate_policy.json",
            code="CANDIDATE_POLICY_INVALID",
        )
        baseline_document = strict_json(
            base_policy_bytes, code="TRUSTED_POLICY_INVALID", label="trusted policy",
        )
        candidate_document = strict_json(
            delta_policy_bytes, code="CANDIDATE_POLICY_INVALID", label="blessed candidate policy",
        )
        if policy_delta_authority_file is None:
            raise VerifyError(
                "POLICY_DELTA_ARGUMENT_REQUIRED",
                "--trusted-candidate-policy needs --policy-delta-authority",
            )
        try:
            allowed_delta = _read_policy_delta_authority(
                policy_delta_authority_file,
                candidate_root=repo,
                baseline_policy_bytes=base_policy_bytes,
                candidate_policy_bytes=delta_policy_bytes,
            )
        except RefreshError as error:
            raise VerifyError(error.code, str(error)) from error
        # A V1/V2 record binds the two profile digests and neither file bytes nor origin
        # claims. Since V3 (#1673) every path admission binds its bytes, and since V4 its
        # origin claim, so a legacy record may still approve a profile change that adds no
        # path, but never a new path. One `admit_paths.py --rekey` writes the V4 delta from
        # the recorded admission.
        if allowed_delta["include_added"]:
            raise VerifyError(
                "POLICY_DELTA_LEGACY_ADDS_PATHS",
                "a V1/V2 policy delta binds no claim, so it cannot admit new paths "
                f"({', '.join(allowed_delta['include_added'])}); re-key the admission to a V4 delta "
                "with admit_paths.py --rekey",
            )
        policy_delta = _classify_policy_delta(baseline_document, candidate_document)
        if policy_delta != allowed_delta:
            raise VerifyError(
                "POLICY_DELTA_UNAUTHORIZED",
                "policy delta differs from the independently approved delta; "
                f"computed={policy_delta} allowed={allowed_delta}",
            )
        candidate_policy_matches_trusted = True
    elif v3_authority:
        assert policy_delta_raw is not None
        if candidate_policy_raw == base_policy_bytes:
            raise VerifyError(
                "POLICY_DELTA_EMPTY",
                "candidate publication policy equals the trusted base policy; omit policy-delta inputs when unchanged",
            )
        # The authority approves what the test-file class rule leaves (an admission made with the
        # rule), or the whole change (one made before it, which named the test files too). The
        # document must equal one of the two derivations exactly.
        attempts = [candidate_policy_raw]
        if split.residual_policy_bytes is not None and (split.added or split.removed):
            attempts.insert(0, split.residual_policy_bytes)
        first_error: RefreshError | None = None
        approved_residual = False
        for approved_policy_bytes in attempts:
            try:
                policy_delta = verify_derived_policy_delta(
                    policy_delta_raw,
                    baseline_policy_bytes=base_policy_bytes,
                    candidate_policy_bytes=approved_policy_bytes,
                    base_blobs=base_blobs,
                    candidate_blobs=candidate_blobs,
                    candidate_policy=candidate_policy,
                    # A V4 authority binds each added path to the origin claim the trusted ledger
                    # derives for it: the same exact records the generated ledger is built from.
                    claim_of=lambda path: admission_claim(path, exact_records.get(path)),
                )
            except RefreshError as error:
                first_error = first_error or error
                continue
            approved_residual = approved_policy_bytes is not candidate_policy_raw
            break
        else:
            assert first_error is not None
            raise VerifyError(first_error.code, str(first_error)) from first_error
        _refuse_claim_bound_binaries(policy_delta_raw, candidate_blobs)
        if approved_residual:
            check_rule_added()
            policy_delta = _full_policy_delta(base_policy_bytes, candidate_policy_raw)
        candidate_policy_matches_trusted = True
    elif policy_delta_raw is None and (split.added or split.removed) and split.residual_policy_bytes is None:
        # The whole profile change is files the trusted class rules admit (or tests they drop
        # with their files): no authority is needed for it.
        check_rule_added()
        policy_delta = _full_policy_delta(base_policy_bytes, candidate_policy_raw)
        candidate_policy_matches_trusted = True

    baseline_bytes = baseline_file.read_bytes()
    baseline, baseline_entries = _validate_public_baseline(
        baseline_bytes,
        base_commit=base_commit,
        base_tree=base_tree,
        base_blobs=base_blobs,
        trusted_policy=trusted_policy,
    )
    generated_ledger, protected, trusted_scope = _generate_ephemeral_ledger(
        baseline=baseline,
        baseline_entries=baseline_entries,
        base_blobs=base_blobs,
        candidate_blobs=candidate_blobs,
        trusted_policy=trusted_policy,
        candidate_policy=candidate_policy,
        exact_records=exact_records,
    )
    if label_set is None:
        label_set = _candidate_label_set(candidate_blobs.get(LEDGER_PATH))
    relabel_public_ledger(generated_ledger, exact_records, label_set)
    generated_ledger = _reconcile_refresh_audit(
        generated=generated_ledger,
        candidate_blobs=candidate_blobs,
        base_blobs=base_blobs,
        base_tree=base_tree,
        authorized_policy_delta=policy_delta,
    )
    generated_ledger_bytes = _canonical_json_bytes(generated_ledger)
    # What a producer commits (#1673): the claims form, with no hash and no audit block.
    committed_ledger_bytes = claims_ledger_bytes(generated_ledger)
    # The export is recomputed over the ledger bytes this candidate is expected to carry:
    # a candidate still on the hashed schema-1 ledger must carry the hashed generation, any
    # other candidate the claims form. Recomputing over bytes the tree will never hold would
    # make the tree-derived digests disagree with publish_audit and the release export.
    expected_ledger_bytes = committed_ledger_bytes
    if _declares_hashed_ledger(candidate_blobs.get(LEDGER_PATH)):
        expected_ledger_bytes = generated_ledger_bytes
    generated_export = _generate_ephemeral_export(
        candidate_blobs=candidate_blobs,
        candidate_policy=candidate_policy,
        ledger_bytes=expected_ledger_bytes,
    )
    # The generated export has ONE committed shape: the policy-derived control.
    # The tree-wide digests stay in ``generated_export`` for the field-by-field
    # comparison, and every writer -- the hosted scratch output and the
    # maintainer's ``make provenance-refresh`` -- emits the same control bytes.
    generated_export_bytes = _canonical_json_bytes(_build_control_document(generated_export))
    return EphemeralControls(
        base_commit=base_commit,
        base_tree=base_tree,
        candidate_tree=candidate_tree,
        candidate_blobs=candidate_blobs,
        base_blobs=base_blobs,
        trusted_raw=trusted_raw,
        baseline_bytes=baseline_bytes,
        candidate_policy_raw=candidate_policy_raw,
        exact_records=exact_records,
        record_patterns=record_patterns,
        record_ids=record_ids,
        approvals=approvals,
        trusted_policy=trusted_policy,
        candidate_policy=candidate_policy,
        candidate_policy_matches_trusted=candidate_policy_matches_trusted,
        policy_delta=policy_delta,
        baseline_entries=baseline_entries,
        protected=protected,
        trusted_scope=trusted_scope,
        generated_ledger=generated_ledger,
        generated_ledger_bytes=generated_ledger_bytes,
        committed_ledger_bytes=committed_ledger_bytes,
        generated_export=generated_export,
        generated_export_bytes=generated_export_bytes,
        rule_test_added=split.added if candidate_policy_matches_trusted else (),
        rule_test_removed=split.removed if candidate_policy_matches_trusted else (),
    )


def _candidate_label_set(raw: bytes | None) -> str:
    """The public label set of the candidate's committed ledger, or the emitted set."""
    if raw is None:
        return PUBLIC_LABEL_SET
    try:
        document = strict_json(raw, code="CANDIDATE_LEDGER_INVALID", label="legacy candidate ledger")
    except VerifyError:
        return PUBLIC_LABEL_SET
    return public_label_set_of(document)


def _declares_hashed_ledger(raw: bytes | None) -> bool:
    """True when a candidate's committed ledger still declares the hashed schema-1 form."""
    if raw is None:
        return False
    try:
        document = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError):
        return False
    return isinstance(document, dict) and document.get("schema_version") == 1


def _refuse_claim_bound_binaries(raw: bytes, candidate_blobs: dict[str, bytes]) -> None:
    """Refuse a V4 admission that binds only the origin claim of a path whose bytes need binding.

    For a path new to the trusted base the publication audit holds a waived file only to the
    candidate's own pin and exempts a VFPU table by its path, so the admission is the only trusted
    decision about those bytes: such a path, and any binary file, must be admitted byte-bound.
    """
    if not is_policy_delta_v4(raw):
        return
    claim_bound = [item["path"] for item in json.loads(raw)["include_added"] if item["binding"] == "claim"]
    if not claim_bound:
        return
    manifest_map: dict[str, dict] = {}
    if MANIFEST_PATH in candidate_blobs:
        manifest_map, findings = load_release_manifest_bytes(candidate_blobs[MANIFEST_PATH], MANIFEST_PATH)
        if findings:
            raise VerifyError("POLICY_DELTA_MANIFEST_UNREADABLE", f"{MANIFEST_PATH}: {findings[0].detail}")
    refused = [path for path in claim_bound
               if requires_byte_binding(path, candidate_blobs.get(path), manifest_map)]
    if refused:
        raise VerifyError(
            "POLICY_DELTA_BINARY_CLAIM_BOUND",
            f"{', '.join(refused)}: a binary file, a VFPU table or a path the release manifest waives is "
            "admitted bound to its claim only; admit it bound to its bytes",
        )


def policy_delta_key_v4(*, repo: Path, base_rev: str, candidate_rev: str) -> str:
    """The file name of the V4 authority that would approve this candidate's profile change.

    The attestation workflows look up ``docs/provenance/policy-deltas-v4/<key>.json`` first. The
    key depends on the two profiles alone -- never on file bytes or the trusted ledger -- so an
    edit to an admitted file selects the same decision. It only selects: verification derives the
    whole document, claims and byte bindings included, and requires the fetched bytes to equal it.
    """
    repo = repo.resolve()
    # The key needs the two profiles alone, so only they are read, not either whole tree.
    baseline_raw = read_tree_file(repo, _rev_tree(repo, _rev_commit(repo, base_rev)), POLICY_PATH)
    candidate_raw = read_tree_file(repo, _rev_tree(repo, _rev_commit(repo, candidate_rev)), POLICY_PATH)
    if baseline_raw is None or candidate_raw is None:
        raise VerifyError("POLICY_MISSING", f"the base or the candidate has no {POLICY_PATH}")
    baseline = strict_json(baseline_raw, code="TRUSTED_POLICY_INVALID", label="trusted policy")
    candidate = strict_json(candidate_raw, code="CANDIDATE_POLICY_INVALID", label="candidate policy")
    try:
        return str(policy_delta_v4_key(baseline, candidate))
    except RefreshError as error:
        raise VerifyError(error.code, str(error)) from error


def policy_delta_key_v4_residual(*, repo: Path, base_rev: str, candidate_rev: str) -> str:
    """The V4 name of what the class rules leave of this profile change, or ``none``.

    The rules (``provenance_ledger.rule_refusal_for_test_file`` and ``rule_refusal_for_doc_file``)
    read each added file's bytes, so both trees are read. ``none`` means the whole change is files
    the rules admit (or tests they drop with their files) and no authority is needed; otherwise this is the name an
    admission made with the rule files its V4 delta under, which ``--policy-delta-key-v4``
    equals when the rule took nothing out.
    """
    repo = repo.resolve()
    return residual_v4_key(
        base_blobs=read_tree(repo, _rev_tree(repo, _rev_commit(repo, base_rev))),
        candidate_blobs=read_tree(repo, _rev_tree(repo, _rev_commit(repo, candidate_rev))),
    )


def residual_v4_key(*, base_blobs: dict[str, bytes], candidate_blobs: dict[str, bytes]) -> str:
    """``policy_delta_key_v4_residual`` for two trees already read."""
    baseline_raw = base_blobs.get(POLICY_PATH)
    candidate_raw = candidate_blobs.get(POLICY_PATH)
    if baseline_raw is None or candidate_raw is None:
        raise VerifyError("POLICY_MISSING", f"the base or the candidate has no {POLICY_PATH}")
    baseline = strict_json(baseline_raw, code="TRUSTED_POLICY_INVALID", label="trusted policy")
    candidate = strict_json(candidate_raw, code="CANDIDATE_POLICY_INVALID", label="candidate policy")
    with tempfile.TemporaryDirectory(prefix="nakagawa-residual-key-") as scratch:
        split = rule_test_split(
            base_policy_bytes=baseline_raw, candidate_policy_bytes=candidate_raw,
            base_blobs=base_blobs, candidate_blobs=candidate_blobs,
            trusted_policy=_load_policy_bytes(
                baseline_raw, Path(scratch), "trusted_policy.json", code="TRUSTED_POLICY_INVALID"),
            candidate_policy=_load_policy_bytes(
                candidate_raw, Path(scratch), "candidate_policy.json", code="CANDIDATE_POLICY_INVALID"),
        )
    if split.added or split.removed:
        if split.residual_policy_bytes is None:
            return "none"
        candidate = strict_json(split.residual_policy_bytes, code="CANDIDATE_POLICY_INVALID", label="residual policy")
    try:
        return str(policy_delta_v4_key(baseline, candidate))
    except RefreshError as error:
        raise VerifyError(error.code, str(error)) from error


def policy_delta_key(*, repo: Path, base_rev: str, candidate_rev: str) -> str:
    """The file name of the V3 authority that would approve this candidate's profile change.

    The attestation workflows fetch ``docs/provenance/policy-deltas-v3/<key>.json`` from the
    private authority with it. The key only selects: verification derives the document
    again and requires the fetched bytes to equal it exactly.
    """
    repo = repo.resolve()
    # The candidate's file hashes are part of a V3 document, so its whole tree is read; the
    # base contributes its profile alone.
    baseline_raw = read_tree_file(repo, _rev_tree(repo, _rev_commit(repo, base_rev)), POLICY_PATH)
    candidate_blobs = read_tree(repo, _rev_tree(repo, _rev_commit(repo, candidate_rev)))
    candidate_raw = candidate_blobs.get(POLICY_PATH)
    if baseline_raw is None or candidate_raw is None:
        raise VerifyError("POLICY_MISSING", f"the base or the candidate has no {POLICY_PATH}")
    baseline = strict_json(baseline_raw, code="TRUSTED_POLICY_INVALID", label="trusted policy")
    candidate = strict_json(candidate_raw, code="CANDIDATE_POLICY_INVALID", label="candidate policy")
    try:
        document = derive_policy_delta_v3(
            baseline, candidate,
            lambda path: hashlib.sha256(candidate_blobs[path]).hexdigest() if path in candidate_blobs else None,
        )
    except RefreshError as error:
        raise VerifyError(error.code, str(error)) from error
    return policy_delta_v3_name(policy_delta_v3_bytes(document))


def verify_ephemeral(
    *,
    repo: Path,
    candidate_rev: str,
    base_rev: str,
    trusted_ledger: Path,
    trusted_baseline: Path,
    output_dir: Path,
    trusted_candidate_policy: Path | None = None,
    policy_delta_authority: Path | None = None,
    require_immutable_revisions: bool = False,
    authority_revision: str | None = None,
    require_exact_blob_approvals: bool = False,
) -> dict:
    """Verify a candidate while materializing provenance controls outside Git.

    The candidate tree is read only through Git objects.  Its legacy ledger and
    export, when present, are compared as untrusted compatibility data; the
    temporary outputs used for the verdict are generated from the trusted base
    baseline, candidate blobs, trusted policy, and external detailed authority.
    """

    repo = repo.resolve()

    if require_immutable_revisions:
        for role, selector in (("candidate", candidate_rev), ("base", base_rev)):
            if len(selector) != 40 or any(c not in "0123456789abcdef" for c in selector):
                raise VerifyError(
                    "MUTABLE_REVISION_REFUSED",
                    f"{role} revision {selector!r} is not a full 40-hex commit SHA",
                )

    candidate_commit = _rev_commit(repo, candidate_rev)
    candidate_tree = _rev_tree(repo, candidate_commit)
    output_dir = output_dir.resolve()
    controls = generate_ephemeral_controls(
        repo=repo,
        candidate_tree=candidate_tree,
        base_rev=base_rev,
        trusted_ledger=trusted_ledger,
        trusted_baseline=trusted_baseline,
        workdir=output_dir,
        trusted_candidate_policy=trusted_candidate_policy,
        policy_delta_authority=policy_delta_authority,
        require_exact_blob_approvals=require_exact_blob_approvals,
    )
    base_commit = controls.base_commit
    base_tree = controls.base_tree
    candidate_tree = controls.candidate_tree
    candidate_blobs = controls.candidate_blobs
    base_blobs = controls.base_blobs
    trusted_raw = controls.trusted_raw
    baseline_bytes = controls.baseline_bytes
    candidate_policy_raw = controls.candidate_policy_raw
    exact_records = controls.exact_records
    record_patterns = controls.record_patterns
    record_ids = controls.record_ids
    approvals = controls.approvals
    trusted_policy = controls.trusted_policy
    candidate_policy = controls.candidate_policy
    candidate_policy_matches_trusted = controls.candidate_policy_matches_trusted
    policy_delta = controls.policy_delta
    baseline_entries = controls.baseline_entries
    protected = controls.protected
    trusted_scope = controls.trusted_scope
    generated_ledger_bytes = controls.generated_ledger_bytes
    generated_export = controls.generated_export
    generated_export_bytes = controls.generated_export_bytes

    findings, debt, blob_approved, blob_unapproved = _ephemeral_verdict_findings(
        candidate_commit=candidate_commit,
        base_commit=base_commit,
        candidate_blobs=candidate_blobs,
        base_blobs=base_blobs,
        candidate_policy=candidate_policy,
        trusted_policy=trusted_policy,
        candidate_policy_matches_trusted=candidate_policy_matches_trusted,
        trusted_scope=trusted_scope,
        protected=protected,
        baseline_entries=baseline_entries,
        exact_records=exact_records,
        record_patterns=record_patterns,
        approvals=approvals,
        require_exact_blob_approvals=require_exact_blob_approvals,
        generated_ledger_bytes=generated_ledger_bytes,
        generated_export=generated_export,
        authorized_policy_delta=policy_delta,
        vendored_change_approved=_vendored_change_approver(controls.trusted_raw, exact_records),
    )
    if not _is_ancestor(repo, base_commit, candidate_commit):
        findings.insert(0, Finding(
            "MERGE_BASE_STALE", "",
            f"base {base_commit} is not an ancestor of candidate {candidate_commit}; the tree that would "
            "result from merging is not the tree this run attested",
        ))

    # The committed form is what a producer adopts; the hashed generation is the content
    # anchor a release passes to publish_audit --provenance-ledger.
    ledger_output = output_dir / LEDGER_OUTPUT_NAME
    hashed_ledger_output = output_dir / HASHED_LEDGER_OUTPUT_NAME
    export_output = output_dir / "PUBLIC_EXPORT.json"
    ledger_output.write_bytes(controls.committed_ledger_bytes)
    hashed_ledger_output.write_bytes(generated_ledger_bytes)
    export_output.write_bytes(generated_export_bytes)

    fatal = [finding for finding in findings if finding.fatal]
    return {
        "tool": "tools/provenance_attest_verify.py",
        "mode": "ephemeral",
        "verdict": "fail" if fatal else "pass",
        "repository_scope": {
            "candidate_commit": candidate_commit,
            "candidate_tree": candidate_tree,
            "base_commit": base_commit,
            "base_tree": base_tree,
        },
        "trusted_ledger_sha256": hashlib.sha256(trusted_raw).hexdigest(),
        "trusted_baseline_sha256": hashlib.sha256(baseline_bytes).hexdigest(),
        "authority_revision": authority_revision,
        "policy_delta": policy_delta,
        "blessed_candidate_policy_sha256": (
            hashlib.sha256(candidate_policy_raw).hexdigest() if policy_delta is not None else None
        ),
        "trusted_record_count": len(record_ids),
        "public_path_count": len(protected),
        "generated_outputs": {
            "ledger_sha256": hashlib.sha256(controls.committed_ledger_bytes).hexdigest(),
            "hashed_ledger_sha256": hashlib.sha256(generated_ledger_bytes).hexdigest(),
            "export_sha256": hashlib.sha256(generated_export_bytes).hexdigest(),
            "ledger_path": str(ledger_output),
            "hashed_ledger_path": str(hashed_ledger_output),
            "export_path": str(export_output),
        },
        "legacy_controls_present": {
            "ledger": LEDGER_PATH in candidate_blobs,
            "export": EXPORT_PATH in candidate_blobs,
        },
        "findings": [finding.as_dict() for finding in findings],
        "fatal_count": len(fatal),
        "maintainer_action_paths": sorted(
            {finding.path for finding in findings if finding.maintainer_action and finding.fatal}
        ),
        "exact_blob_approvals_required": require_exact_blob_approvals,
        "blob_approvals_available": len(approvals),
        "blobs_approved_this_candidate": sorted(blob_approved, key=lambda item: item["path"]),
        "blobs_unapproved": sorted(blob_unapproved, key=lambda item: item["path"]),
        "grandfathered_debt_count": len(debt),
        "grandfathered_debt": debt,
    }


def _policy_findings(
    candidate_policy,
    trusted_policy,
    *,
    authorized_delta: dict | None = None,
) -> list[Finding]:
    """Publication scope may tighten in a pull request; it may never loosen."""
    findings: list[Finding] = []
    authorized_exclude_removed = set((authorized_delta or {}).get("exclude_removed", ()))
    dropped = sorted(
        (trusted_policy.exclude_paths - candidate_policy.exclude_paths)
        - authorized_exclude_removed
    )
    for path in dropped:
        findings.append(Finding(
            "POLICY_SUBSTITUTION", POLICY_PATH,
            f"candidate policy removes the trusted exclusion of {path}",
        ))
    for attribute in ("exclude_globs", "exclude_prefixes"):
        trusted_values = set(getattr(trusted_policy, attribute, ()) or ())
        candidate_values = set(getattr(candidate_policy, attribute, ()) or ())
        for value in sorted(trusted_values - candidate_values):
            findings.append(Finding(
                "POLICY_SUBSTITUTION", POLICY_PATH,
                f"candidate policy removes the trusted {attribute} entry {value}",
            ))
    return findings


def _declared_path_findings(
    candidate: dict[str, bytes],
    base: dict[str, bytes],
    candidate_policy,
    trusted_policy,
    materialized_outside: frozenset[str] = frozenset(),
) -> list[Finding]:
    """A published path the profile declares but the tree does not carry.

    The ledger is built from tracked files intersected with include_paths, and
    the inherited universe is the trusted base policy over the paths still
    present in the candidate tree.  A declaration whose file is gone therefore
    leaves the audited universe through both filters at once: no ledger entry,
    no export contribution, no inherited claim and no finding.  The profile
    still says the path ships, so the policy document and the tree disagree
    about what is published -- silently.

    Dropping the declaration is legitimate, but it is a policy change and
    belongs to a maintainer-admitted delta (AGENTS.md section 4), not to an edit
    of the tree that leaves the profile behind.  What is refused here is
    exactly that quiet form, and a declaration invented for a path that never
    existed.
    """
    findings: list[Finding] = []
    # An entry the TRUSTED base already declared and already could not resolve
    # is debt this change did not create.  It stays visible in the report, and
    # it is left non-fatal so a stale profile does not block every change until
    # somebody removes the entry.
    inherited_debt = {
        entry for entry in trusted_policy.include_paths
        if trusted_policy.resolve(entry).path not in base
    }
    for entry in sorted(candidate_policy.include_paths):
        if entry in materialized_outside:
            # This run generates that control outside the candidate tree by
            # design, so its absence from the tree is the mode, not a defect.
            continue
        if candidate_policy.resolve(entry).path in candidate:
            continue
        if entry in inherited_debt:
            findings.append(Finding(
                "INCLUDED_PATH_UNTRACKED", entry,
                "the profile declares this path as published, but the trusted base tree has no "
                "such file either, so the declaration resolved to nothing before this change; "
                "remove it from the profile by a maintainer-admitted policy delta",
                fatal=False,
            ))
        else:
            findings.append(Finding(
                "INCLUDED_PATH_UNTRACKED", entry,
                "the profile declares this path as published, but the candidate tree has no such "
                "file, so it is in no ledger, no export and no protected universe; keep tracking "
                "the file, or remove the declaration from the profile in the same change",
            ))
    return findings


#: Export fields whose value is security-relevant and therefore recomputed.
#: Older exports may carry ``candidate_tree``; it is advisory and the actual
#: candidate tree is bound by the verdict's repository_scope.
EXPORT_ADVISORY_FIELDS = frozenset({"candidate_tree", "source_tree"})


def _export_findings(candidate: dict[str, bytes], policy) -> list[Finding]:
    """Recompute the public export and compare it, field for field.

    Checking one digest was not enough. Every other field -- the policy digest,
    the included-content digest, the counts, the exclusion lists, the schema
    version -- was accepted from the candidate, so a coherent ledger digest
    bought silence on all of them. Rather than hand-writing a check per field,
    build the canonical document with the same generator the release process
    uses and compare the whole object.
    """
    export_raw = candidate.get(EXPORT_PATH)
    if export_raw is None:
        return [Finding("EXPORT_MISSING", EXPORT_PATH, "candidate tree has no public export control file")]
    try:
        declared = strict_json(export_raw, code="EXPORT_UNREADABLE", label="public export")
    except VerifyError as error:
        return [Finding("EXPORT_UNREADABLE", EXPORT_PATH, str(error))]
    ledger_raw = candidate.get(LEDGER_PATH)
    manifest_raw = candidate.get(MANIFEST_PATH)
    if ledger_raw is None:
        return [Finding("EXPORT_UNREADABLE", EXPORT_PATH, "candidate tree has no provenance ledger to export")]

    files = [(path, b"" if path == EXPORT_PATH else raw) for path, raw in sorted(candidate.items())]
    canonical = _build_export_document(
        policy, files,
        provenance_ledger=ledger_raw,
        manifest=manifest_raw,
    )
    return _export_field_findings(declared, canonical, label="export")


def _workflow_events(raw: bytes) -> list[str] | None:
    """The events of a workflow's ``on:`` block, or ``None`` when the file is not in the one plain form.

    Only the form the trusted workflow uses is read. The first content line is at
    column 0. Every content line at column 0 is one of the workflow's top-level
    keys (``_WORKFLOW_KEYS``), and exactly one of them is ``on:``. Under it comes
    one bare event name per line at two spaces, its settings indented below.
    Every content line of the block, and every line at column 0, is a complete
    ``key:`` or ``key: value`` whose value ends on its own line (``_KEY_LINE``).

    Anything else gives ``None``: a scalar or flow ``on:``; a quoted, escaped or
    repeated key; a merge key; a second YAML document; an event line that is not
    a bare name; a quoted scalar, flow sequence or block scalar left open at the
    end of a line; a line break that is not a line feed. The last two matter
    because an open value continues on the following lines, and one of those in
    column 0 that reads like a key would end the block here while a YAML reader
    goes on to a real event after it. The caller refuses what this cannot read
    instead of guessing what GitHub's YAML reader would make of it.

    This is a shape check, not a YAML parser, and it was compared with two YAML
    libraries, not with GitHub's own reader. Review of the edit and the CI
    verdict's approval rule remain the controls.
    """
    try:
        text = raw.decode("utf-8").replace("\r\n", "\n")
    except UnicodeDecodeError:
        return None
    if any(separator in text for separator in _FOREIGN_LINE_BREAKS):
        return None
    lines = [line.rstrip(" ") for line in text.split("\n")]
    content = [(index, line) for index, line in enumerate(lines) if line and not line.lstrip(" ").startswith("#")]
    if not content or content[0][1].startswith(" "):
        return None
    on_lines: list[int] = []
    for index, line in content:
        if line.startswith(" "):
            continue
        key = _KEY_LINE.fullmatch(line)
        if key is None or key.group(2) not in _WORKFLOW_KEYS:
            return None
        if key.group(2) == "on":
            on_lines.append(index)
    if len(on_lines) != 1 or not re.fullmatch("on:(?: +#.*)?", lines[on_lines[0]]):
        return None
    events: list[str] = []
    for index, line in content:
        if index <= on_lines[0]:
            continue
        key = _KEY_LINE.fullmatch(line)
        if key is None:
            return None
        indent = len(key.group(1))
        if indent == 0:
            break
        if indent == 2:
            event = _EVENT_LINE.fullmatch(line)
            if event is None:
                return None
            events.append(event.group(1))
        elif indent < 2 or not events:
            return None
    if not events or len(set(events)) != len(events):
        return None
    return events


def _reserved_context_text(text: str, *, strip_marks: bool = False) -> str:
    """``text`` as a static YAML job name compares: escapes resolved, white space folded.

    A job name reaches GitHub after YAML has resolved double-quoted escapes and folded a
    multi-line or block scalar into one line, so ``"Trusted provenance\\x20attestation"``
    and a ``>-`` scalar split over two lines both name the reserved context without holding
    it as one byte run.  Escapes are resolved wherever they appear, every run of white
    space (line breaks included) becomes one space, and case and compatibility forms are
    folded.

    This reading can lose a match the byte run has: NFKC composes a combining mark with
    the letter before it, so the reserved name followed by U+0301 no longer ends in its
    own last letter.  ``strip_marks`` gives the reading that survives that: the text is
    decomposed (NFKD) and every combining mark is dropped, before and after case folding.
    Neither reading replaces the byte search; ``_names_reserved_context`` asks all three.
    A name computed by an expression (``${{ }}``) is outside any static reading; the
    trusted CI verdict judges each context by its producer instead.
    """

    def resolve(match: re.Match[str]) -> str:
        whole: str = match.group(0)
        digits: str | None = match.group(1) or match.group(2) or match.group(3)
        if digits is not None:
            point = int(digits, 16)
            return chr(point) if point <= 0x10FFFF else whole
        if match.group(4) is not None:
            return ""
        return _YAML_ESCAPES.get(match.group(5), whole)

    resolved = _YAML_ESCAPE.sub(resolve, text)
    if strip_marks:
        decomposed = unicodedata.normalize("NFKD", resolved).casefold()
        folded = "".join(
            character for character in unicodedata.normalize("NFKD", decomposed)
            if not unicodedata.category(character).startswith("M")
        )
    else:
        folded = unicodedata.normalize("NFKC", resolved).casefold()
    return " ".join(folded.split())


def _names_reserved_context(raw: bytes) -> bool:
    """Whether a workflow's bytes name the reserved required-check context.

    Three readings, and any one of them is a match: the context as one byte run, which
    is the original check and stays the floor; its composed, case-folded static YAML
    spelling; and that spelling with combining marks dropped.  The later readings only
    add matches to the first, so the tripwire never flags less than the byte search.
    """
    if TRUSTED_CONTEXT.encode("utf-8") in raw:
        return True
    text = raw.decode("utf-8", errors="replace")
    return any(
        _reserved_context_text(TRUSTED_CONTEXT, strip_marks=strip_marks)
        in _reserved_context_text(text, strip_marks=strip_marks)
        for strip_marks in (False, True)
    )


def _ci_findings(candidate: dict[str, bytes], trusted: dict[str, bytes]) -> list[Finding]:
    """Refuse a candidate that disarms this gate or answers to its check name.

    GitHub matches required status checks by *context name*.  A candidate
    workflow declaring a job named like this gate's check therefore produces a
    second, candidate-controlled result under the required context.  That is a
    merge-path bypass whatever the verifier concludes, so the name is reserved.

    The gate's own workflow must keep running the default branch's definition.
    Its triggers are therefore held to ``TRUSTED_WORKFLOW_EVENTS``, by shape and
    not by one event's name: the workflow can leave ``pull_request_target`` for
    ``workflow_run`` without this check changing again.
    """
    findings: list[Finding] = []
    for path, raw in sorted(candidate.items()):
        if not path.startswith(WORKFLOW_PREFIX) or path == TRUSTED_WORKFLOW:
            continue
        if _names_reserved_context(raw):
            findings.append(Finding(
                "CI_CONTEXT_COLLISION", path,
                f"workflow names the reserved required-check context {TRUSTED_CONTEXT!r}; "
                "a second job under that context would satisfy the merge rule without this gate",
            ))
    candidate_workflow = candidate.get(TRUSTED_WORKFLOW)
    trusted_workflow = trusted.get(TRUSTED_WORKFLOW)
    if trusted_workflow is not None and candidate_workflow is None:
        findings.append(Finding(
            "TRUSTED_WORKFLOW_WEAKENED", TRUSTED_WORKFLOW,
            "candidate deletes the trusted provenance gate workflow",
        ))
    elif candidate_workflow is not None and candidate_workflow != trusted_workflow:
        # A workflow the base does not have yet is the change that introduces
        # this gate.  It cannot weaken a predecessor that does not exist, but
        # its content must still be the shape the gate depends on.
        events = _workflow_events(candidate_workflow)
        if events is None:
            findings.append(Finding(
                "TRUSTED_WORKFLOW_WEAKENED", TRUSTED_WORKFLOW,
                "candidate workflow's `on:` block is not one plain event name per line, so its triggers "
                "cannot be checked",
            ))
        else:
            foreign = sorted(set(events) - TRUSTED_WORKFLOW_EVENTS)
            if foreign:
                findings.append(Finding(
                    "TRUSTED_WORKFLOW_WEAKENED", TRUSTED_WORKFLOW,
                    f"candidate workflow runs on {', '.join(foreign)}; only "
                    f"{', '.join(sorted(TRUSTED_WORKFLOW_EVENTS))} are allowed, because any other event can "
                    "run a workflow definition the pull request controls",
                ))
            if not TRUSTED_WORKFLOW_PULL_REQUEST_EVENTS & set(events):
                findings.append(Finding(
                    "TRUSTED_WORKFLOW_WEAKENED", TRUSTED_WORKFLOW,
                    "candidate workflow no longer runs for pull requests: it has neither "
                    f"{' nor '.join(sorted(TRUSTED_WORKFLOW_PULL_REQUEST_EVENTS))}",
                ))
        # The gate's own job keeps the context in its plain, literal spelling.
        if TRUSTED_CONTEXT.encode("utf-8") not in candidate_workflow:
            findings.append(Finding(
                "TRUSTED_WORKFLOW_WEAKENED", TRUSTED_WORKFLOW,
                f"candidate workflow does not carry {TRUSTED_CONTEXT!r}",
            ))
        if trusted_workflow is not None:
            findings.append(Finding(
                "TRUSTED_WORKFLOW_MODIFIED", TRUSTED_WORKFLOW,
                "candidate modifies the trusted gate workflow; the base version governed this run, "
                "so the edit takes effect only after a human reviews and merges it",
                fatal=False,
            ))
    return findings


def verify(
    *,
    repo: Path,
    candidate_rev: str,
    base_rev: str,
    trusted_ledger: Path,
    workdir: Path,
    require_immutable_revisions: bool = False,
    authority_revision: str | None = None,
    require_exact_blob_approvals: bool = False,
) -> dict:
    """Return a verdict for ``candidate_rev`` against external trusted authority."""
    repo = repo.resolve()
    if require_immutable_revisions:
        # A branch name is a moving target: resolving it twice can name two
        # different trees.  CI must pass the exact SHAs the event carried, so
        # the verdict is about the commits actually under review.
        for role, selector in (("candidate", candidate_rev), ("base", base_rev)):
            if len(selector) != 40 or any(c not in "0123456789abcdef" for c in selector):
                raise VerifyError(
                    "MUTABLE_REVISION_REFUSED",
                    f"{role} revision {selector!r} is not a full 40-hex commit SHA",
                )
    trusted_ledger = trusted_ledger.resolve()
    try:
        trusted_ledger.relative_to(repo)
    except ValueError:
        pass
    else:
        raise VerifyError(
            "TRUSTED_INPUT_CANDIDATE_CONTROLLED",
            "the trusted detailed ledger must live outside the repository under verification",
        )
    if not trusted_ledger.is_file():
        raise VerifyError("TRUSTED_INPUT_MISSING", "the trusted detailed ledger is unavailable")
    # The scratch holds candidate-controlled policy bytes, so it gets the same two guards as
    # the ephemeral scratch: never inside the tree under verification, and never over the
    # trusted input it is verified against.
    workdir = workdir.resolve()
    if _path_is_within(workdir, repo):
        raise VerifyError(
            "OUTPUT_CANDIDATE_CONTROLLED",
            "provenance scratch must live outside the repository under verification",
        )
    for name in ("trusted_policy.json", "candidate_policy.json"):
        if (workdir / name).resolve() == trusted_ledger:
            raise VerifyError(
                "OUTPUT_TRUSTED_INPUT_COLLISION",
                f"provenance scratch would overwrite trusted input: {trusted_ledger}",
            )

    candidate_commit = _rev_commit(repo, candidate_rev)
    base_commit = _rev_commit(repo, base_rev)
    candidate_tree = _rev_tree(repo, candidate_commit)
    base_tree = _rev_tree(repo, base_commit)
    candidate_blobs = read_tree(repo, candidate_tree)
    base_blobs = read_tree(repo, base_tree)

    trusted_raw = trusted_ledger.read_bytes()
    exact_records, record_patterns, record_ids = load_trusted_records(trusted_raw)
    approvals = load_trusted_approvals(trusted_raw) if require_exact_blob_approvals else {}
    for (approved_path, _digest), reviewed_approval in approvals.items():
        if reviewed_approval["record_id"] not in record_ids:
            raise VerifyError(
                "TRUSTED_LEDGER_INVALID",
                f"a blob approval for {approved_path} cites a record that does not exist",
            )

    trusted_policy = _load_policy_bytes(
        base_blobs.get(POLICY_PATH) or b"", workdir, "trusted_policy.json", code="TRUSTED_POLICY_INVALID",
    )
    candidate_policy_raw = candidate_blobs.get(POLICY_PATH)
    if candidate_policy_raw is None:
        raise VerifyError("CANDIDATE_POLICY_MISSING", f"candidate tree has no {POLICY_PATH}")
    candidate_policy = _load_policy_bytes(
        candidate_policy_raw, workdir, "candidate_policy.json", code="CANDIDATE_POLICY_INVALID",
    )

    candidate_ledger = _parse_json_blob(candidate_blobs, LEDGER_PATH, code="CANDIDATE_LEDGER_INVALID")
    candidate_entries = _entry_map(candidate_ledger, code="CANDIDATE_LEDGER_INVALID", label="candidate ledger")
    base_entries: dict[str, dict] = {}
    if LEDGER_PATH in base_blobs:
        base_entries = _entry_map(
            _parse_json_blob(base_blobs, LEDGER_PATH, code="TRUSTED_BASE_LEDGER_INVALID"),
            code="TRUSTED_BASE_LEDGER_INVALID", label="trusted base ledger",
        )

    findings: list[Finding] = []
    # -- merge-tree identity -------------------------------------------
    #
    # This gate attests the pull request HEAD tree. The repository allows
    # merge, squash and rebase. All three produce a final tree equal to the
    # head tree -- but only when the base is already an ancestor of the head,
    # because then there is nothing to reconcile and no conflict-resolution
    # bytes can appear after verification. When the head is behind, the merge
    # result is a tree this run never saw, so the verdict does not describe
    # what would land.
    if not _is_ancestor(repo, base_commit, candidate_commit):
        findings.append(Finding(
            "MERGE_BASE_STALE", "",
            f"base {base_commit} is not an ancestor of candidate {candidate_commit}; the tree "
            "that would result from merging is not the tree this run attested, so no verdict "
            "is issued for it. Update the branch and re-run",
        ))
    findings.extend(_policy_findings(candidate_policy, trusted_policy))
    findings.extend(_declared_path_findings(
        candidate_blobs, base_blobs, candidate_policy, trusted_policy,
    ))
    findings.extend(_ci_findings(candidate_blobs, base_blobs))

    for error in validate_ledger(candidate_ledger, require_hashes=True, require_resolved=True):
        findings.append(Finding("LEDGER_SCHEMA", LEDGER_PATH, error))

    # -- the trusted protected universe --------------------------------
    #
    # The candidate's own policy must not decide what the gate looks at.
    # Letting it do so was a complete bypass: change an implementation file,
    # drop it from include_paths, delete its ledger entry, regenerate the
    # export, and every downstream check simply stopped seeing the path.
    #
    # Scope is therefore anchored to the TRUSTED base policy over the TRUSTED
    # base tree, and may only ever widen.
    trusted_scope = {
        path for path in base_blobs
        if trusted_policy.resolve(path).disposition == "included"
    }
    candidate_included = {
        path for path in candidate_blobs
        if candidate_policy.resolve(path).disposition == "included"
    }
    # Still present in the candidate tree, so deletion is not what happened.
    inherited = {path for path in trusted_scope if path in candidate_blobs}
    for path in sorted(inherited - candidate_included):
        findings.append(Finding(
            "TRUSTED_SCOPE_VIOLATION", path,
            "the path is protected in the trusted base universe and still exists in the "
            "candidate tree, but the candidate policy no longer includes it; publication "
            "scope may widen, never narrow",
        ))
    # A new implementation-bearing file must enter the universe. It may be
    # legitimately out only if the TRUSTED policy's own exclusion rules cover
    # it -- the candidate cannot except itself -- and the candidate policy still
    # excludes it too, so a dropped exclusion cannot leave it unclassified.
    for path in sorted(set(candidate_blobs) - set(base_blobs) - candidate_included):
        if not _admission_requires_implementation(path):
            continue
        if _excluded_by_both(path, trusted_policy, candidate_policy):
            continue
        findings.append(Finding(
            "TRUSTED_SCOPE_VIOLATION", path,
            "new implementation-bearing path is neither included by the candidate policy nor "
            "excluded by both the trusted and the candidate policy, so it would enter the tree unverified",
        ))
    findings.extend(_case_collision_findings(candidate_blobs, base_blobs))
    findings.extend(_vendored_manifest_findings(
        candidate_blobs, base_blobs,
        change_approved=_vendored_change_approver(trusted_raw, exact_records),
    ))

    # Everything the gate must reason about: never narrower than the trusted
    # universe, widened by whatever the candidate additionally publishes.
    protected = (inherited | candidate_included) & set(candidate_blobs)
    for path in sorted(protected - set(candidate_entries)):
        findings.append(Finding("LEDGER_COVERAGE", path, "protected path has no provenance ledger entry"))
    for path in sorted(set(candidate_entries) - protected):
        findings.append(Finding(
            "LEDGER_COVERAGE", path,
            "ledger entry does not correspond to a protected candidate path",
        ))
    included = protected

    # The export pins the digest of the ledger blob it was generated against.
    # publish_audit already checks this, but publish_audit runs in a
    # candidate-defined workflow; re-stating it here means a neutered hygiene
    # job cannot hide a ledger edited without regeneration.
    findings.extend(_export_findings(candidate_blobs, candidate_policy))

    public_record_ids = {
        record_id for record_id in
        (_claim(entry)[1] for entry in candidate_entries.values())
        if record_id is not None
    }
    debt: list[dict] = []
    changed_unattested: list[dict] = []
    unapproved_blobs: list[dict] = []
    approved_blobs: list[dict] = []

    for path in sorted(included & set(candidate_entries)):
        entry = candidate_entries[path]
        classification, record_id = _claim(entry)

        # Tier A -- content binding. A claims-only ledger (#1673) holds no hash to compare:
        # its entries were generated from this same tree, so the comparison only ever proved
        # self-consistency. The hosted attestation binds content by regenerating the hashed
        # ledger from blobs, and the release builds that hashed ledger from trusted authority.
        if path not in UNHASHED_PATHS and not is_claims_ledger(candidate_ledger):
            actual = hashlib.sha256(candidate_blobs[path]).hexdigest()
            if entry.get("sha256") != actual:
                findings.append(Finding(
                    "CONTENT_MISMATCH", path,
                    "ledger hash does not match the candidate bytes under review",
                ))

        # Tier A -- anchor integrity.  A named record must exist and speak
        # about this path; neither is negotiable and neither is grandfathered.
        # ``_record_covers`` is the whole question: does trusted authority
        # cover this path under this id?  An id the authority does not hold
        # covers nothing, so a separate existence test would be a branch no
        # test could distinguish -- and an untestable check reads like a
        # guarantee without being one.  The property is pinned directly in
        # test_an_unknown_record_id_covers_nothing.
        if record_id is not None and not _record_covers(
            path, record_id, exact_records, record_patterns
        ):
            # One code, one wording, whether the named record is absent from
            # the trusted ledger or merely says nothing about this path.
            # Distinguishing them externally would turn the gate into an
            # oracle for which private record ids exist, so the candidate's
            # own guess is not echoed back either.
            findings.append(Finding(
                "TRUSTED_RECORD_UNRESOLVED", path,
                "the record id this entry names is not resolvable to trusted authority "
                "covering this path; the attestation is unbacked",
            ))

        # Tier B -- the grandfathering predicate.
        #
        # The authority derives exactly one claim for a path.  When the
        # candidate's claim differs from it, that difference survives only
        # while BOTH halves of the reviewed state are frozen: the claim as the
        # trusted base ledger recorded it, and the bytes as the trusted base
        # tree recorded them.  Freezing the claim alone would let a candidate
        # swap implementation content underneath an inherited attestation --
        # attestation inheritance -- so content identity is part of the tuple,
        # not a side note.
        expected_class, expected_evidence = _class_for(path, exact_records.get(path))
        # Take the record id from the evidence the generator would emit, not
        # from the raw record map: a deterministic classification carries no
        # record id even when some record happens to name the path.
        expected_record = expected_evidence.get("record_id")
        # Comparison always uses the real id; only what is *reported* is
        # redacted, so redaction can never change a verdict.
        shown_record = _disclosable(expected_record, public_record_ids)
        backing = _backing(path, exact_records, record_patterns)

        base_entry = base_entries.get(path)
        base_claim = _claim(base_entry) if base_entry is not None else None
        # A path the trusted base treated as implementation may not be
        # relabelled into a class that is not content-gated. Doing so would
        # buy exemption from exact-blob approval by editing the candidate's
        # own ledger.
        #
        # The floor is trusted *derivation*, not the base claim: when authority
        # itself derives a non-implementation class, moving the ledger onto it
        # is a correction of an over-claim, not a downgrade. Only a path
        # authority still calls implementation is protected here.
        if (
            base_entry is not None
            and base_entry.get("classification") in IMPLEMENTATION_CLASSES
            and classification not in IMPLEMENTATION_CLASSES
            and expected_class in IMPLEMENTATION_CLASSES
        ):
            findings.append(Finding(
                "CLASSIFICATION_DOWNGRADE", path,
                f"the trusted base ledger classifies this path {base_entry['classification']!r}, "
                f"which is content-gated; the candidate reclassifies it {classification!r}, "
                "which is not. Security treatment may not be reduced",
            ))
        claim = (classification, record_id)
        agrees = claim == (expected_class, expected_record) and expected_class != "unresolved"
        claim_frozen = base_claim == claim
        content_frozen = path in base_blobs and base_blobs[path] == candidate_blobs[path]

        record_finding = _exact_record_finding_for_change(
            path,
            base_blobs=base_blobs,
            candidate_blobs=candidate_blobs,
            exact_records=exact_records,
        )
        if record_finding == "TRUSTED_PATH_MISSING":
            findings.append(Finding(
                record_finding, path,
                "trusted detailed authority has no exact path-specific record for this added or changed "
                "executable/security-sensitive path",
                maintainer_action=True,
            ))
        elif record_finding == "TRUSTED_PATH_UNQUALIFIED":
            findings.append(Finding(
                record_finding, path,
                "the exact trusted record for this added or changed executable/security-sensitive path "
                "is not implementation-grade",
                maintainer_action=True,
            ))
        elif record_finding == "TEST_RULE_REFUSED":
            findings.append(Finding(
                record_finding, path,
                "this test was published under the test-file class rule with no exact trusted record, and "
                f"the rule no longer admits it at this head ({rule_refusal_for_test_file(path, candidate_blobs)}); "
                "it needs a record, or the change that made the rule refuse it must go",
                maintainer_action=True,
            ))

        # -- optional exact-blob authorization ----------------------------
        #
        # Path authority is the normal policy.  The former per-revision blob
        # gate remains available only when a caller explicitly requests the
        # higher-assurance mode, and it still runs before the claim ratchet's
        # early exit.
        if (
            require_exact_blob_approvals
            and not content_frozen
            and (classification in IMPLEMENTATION_CLASSES or _admission_requires_implementation(path))
        ):
            digest = hashlib.sha256(candidate_blobs[path]).hexdigest()
            approval = approvals.get((path, digest))
            reason = (
                "new executable/security-sensitive path" if path not in base_blobs
                else "executable/security-sensitive bytes changed"
            )
            if approval is None:
                findings.append(Finding(
                    "BLOB_UNAPPROVED", path,
                    f"{reason}: the trusted authority has no reviewed-blob approval for this exact "
                    f"content (sha256 {digest}); path coverage is not content approval",
                ))
                unapproved_blobs.append({"path": path, "sha256": digest, "reason": reason})
            else:
                approved_class = public_class_for(path, approval["classification"])
                if approval["record_id"] != expected_record:
                    findings.append(Finding(
                        "BLOB_APPROVAL_RECORD_MISMATCH", path,
                        "the blob approval cites a record that is not the exact record covering this "
                        f"path; authority derives record_id={shown_record!r}",
                    ))
                elif approved_class != classification or approved_class != expected_class:
                    findings.append(Finding(
                        "BLOB_APPROVAL_CLASS_MISMATCH", path,
                        f"the blob approval authorizes classification {approved_class!r}, but the "
                        f"ledger claims {classification!r} and authority derives {expected_class!r}",
                    ))
                else:
                    approved_blobs.append({"path": path, "sha256": digest})

        if agrees:
            continue

        # The claimed record id is deliberately absent. It is attacker-authored
        # text, and echoing it into a public log alongside a resolution result
        # is the shape of an oracle for which private ids exist.
        detail_suffix = (
            f"trusted authority derives ({expected_class!r}, record_id={shown_record!r}) "
            f"but the ledger claims classification {classification!r}; "
            f"authority coverage for this path is {backing!r}"
        )
        if not claim_frozen:
            reason = "new public path" if base_claim is None else "restated provenance claim"
            findings.append(Finding("CLAIM_UNBACKED", path, f"{reason}: {detail_suffix}"))
        elif not content_frozen:
            # The claim is inherited but the bytes are not the reviewed bytes.
            findings.append(Finding(
                "CONTENT_UNATTESTED", path,
                "content changed under an inherited provenance claim that the trusted "
                f"authority does not support: {detail_suffix}",
            ))
            changed_unattested.append({"path": path, "backing": backing})
        else:
            # Tier C -- both halves frozen; report, never fail.
            debt.append({
                "path": path,
                "claimed": classification,
                "claimed_record_id": record_id,
                "trusted": expected_class,
                "trusted_record_id": shown_record,
                "backing": backing,
            })

    fatal = [finding for finding in findings if finding.fatal]
    return {
        "tool": "tools/provenance_attest_verify.py",
        "verdict": "fail" if fatal else "pass",
        "repository_scope": {
            "candidate_commit": candidate_commit,
            "candidate_tree": candidate_tree,
            "base_commit": base_commit,
            "base_tree": base_tree,
        },
        "trusted_ledger_sha256": hashlib.sha256(trusted_raw).hexdigest(),
        "authority_revision": authority_revision,
        "trusted_record_count": len(record_ids),
        "public_path_count": len(included),
        "findings": [finding.as_dict() for finding in findings],
        "fatal_count": len(fatal),
        "maintainer_action_paths": sorted(
            {finding.path for finding in findings if finding.maintainer_action and finding.fatal}
        ),
        "exact_blob_approvals_required": require_exact_blob_approvals,
        "blob_approvals_available": len(approvals),
        "blobs_approved_this_candidate": sorted(approved_blobs, key=lambda i: i["path"]),
        "blobs_unapproved": sorted(unapproved_blobs, key=lambda i: i["path"]),
        "grandfathered_debt_count": len(debt),
        "grandfathered_debt": debt,
        "changed_unattested_paths": sorted(changed_unattested, key=lambda item: item["path"]),
    }


def _print_report(verdict: dict, *, show_debt: bool) -> None:
    scope = verdict["repository_scope"]
    print("trusted provenance attestation" + (" (ephemeral controls)" if verdict.get("mode") == "ephemeral" else ""))
    print(f"  candidate commit : {scope['candidate_commit']}")
    print(f"  candidate tree   : {scope['candidate_tree']}")
    print(f"  base commit      : {scope['base_commit']}")
    # Keep the public text report to aggregate counts.  The machine-readable
    # verdict still carries the digest for local binding, but a CI summary must
    # not publish even a derived value from the private authority.
    print("  trusted ledger   : external authority (details withheld)")
    if verdict.get("mode") == "ephemeral":
        print(f"  trusted baseline : {verdict['trusted_baseline_sha256']}")
        generated = verdict.get("generated_outputs", {})
        print(f"  generated ledger : {generated.get('ledger_sha256', 'unavailable')}")
        print(f"  generated export : {generated.get('export_sha256', 'unavailable')}")
        legacy = verdict.get("legacy_controls_present", {})
        print(
            "  legacy controls  : "
            f"ledger={'present' if legacy.get('ledger') else 'absent'}, "
            f"export={'present' if legacy.get('export') else 'absent'} (untrusted compatibility data)"
        )
    if verdict.get("authority_revision"):
        print(f"  authority rev    : {verdict['authority_revision']}")
    print(
        "  content policy   : "
        + (
            "exact reviewed-blob approvals required"
            if verdict.get("exact_blob_approvals_required")
            else "trusted path authority; exact reviewed-blob approvals optional"
        )
    )
    print(f"  public paths     : {verdict['public_path_count']}")
    fatal = [item for item in verdict["findings"] if item["fatal"]]
    reported = [item for item in verdict["findings"] if not item["fatal"]]
    for item in reported:
        print(f"  NOTE  {item['code']}: {item['path']}: {item['detail']}")
    for item in fatal:
        print(f"  FAIL  {item['code']}: {item['path']}: {item['detail']}")
    approved = verdict.get("blobs_approved_this_candidate", [])
    if approved and verdict.get("exact_blob_approvals_required"):
        print(f"  exact-blob approvals matched: {len(approved)}")
        for item in approved:
            print(f"          {item['path']} sha256={item['sha256']}")
    debt = verdict["grandfathered_debt"]
    by_backing: dict[str, int] = {}
    for item in debt:
        by_backing[item["backing"]] = by_backing.get(item["backing"], 0) + 1
    summary = ", ".join(f"{count} {name}" for name, count in sorted(by_backing.items()))
    print(f"  grandfathered ledger debt: {verdict['grandfathered_debt_count']} path(s)"
          + (f" ({summary})" if summary else ""))
    print("      remedy: 'exact'/'deterministic' backing means the public entry can simply be "
          "corrected to what authority derives; 'blanket'/'none' needs a trusted record first")
    if show_debt:
        for item in debt:
            print(f"          [{item['backing']}] {item['path']}: "
                  "public claim differs; private record details withheld")
    _print_guidance(verdict)
    print(f"  verdict: {verdict['verdict'].upper()} ({verdict['fatal_count']} fatal finding(s))")


def _needs_maintainer(item: dict) -> bool:
    """Whether only a maintainer can clear this finding.

    The per-finding flag is authoritative, an explicit ``False`` included: a scope
    narrowing is ``TRUSTED_SCOPE_VIOLATION`` too, but it is the author's own change.  The
    code set is the fallback only for a verdict written before the flag existed.
    """
    if "maintainer_action" in item:
        return bool(item["maintainer_action"])
    return item.get("code") in MAINTAINER_ACTION_CODES


def _print_guidance(verdict: dict) -> None:
    """Say, in plain words, who has to act on the remaining findings.

    A pull request that only adds or touches a path the trusted authority has no
    exact record for fails closed by design -- the record lives outside the
    repository and no contributor can create one.  Reporting that as a bare
    "FAIL" reads as "your change is wrong", which is both untrue and the single
    biggest source of contributor friction.  The verdict is unchanged; only the
    explanation names the actor.
    """
    fatal = [item for item in verdict["findings"] if item["fatal"]]
    maintainer = [item for item in fatal if _needs_maintainer(item)]
    if not maintainer:
        if fatal:
            print("  what you need to do: fix the finding(s) above in this pull request. "
                  "They are about your change, not about maintainer bookkeeping.")
        return
    paths = sorted({item["path"] for item in maintainer})
    if len(maintainer) == len(fatal):
        print(f"  nothing for you to do: a maintainer will admit these {len(paths)} new or "
              "unrecorded file(s). The protected provenance ledger is maintained outside this "
              "repository, so only a maintainer can add the record. Your change itself is not "
              "the problem; this check will pass once the admission lands.")
    else:
        print(f"  a maintainer will admit these {len(paths)} new or unrecorded file(s) "
              "(nothing for you to do about those), but the other finding(s) above are about "
              "your change and do need your attention.")
    for path in paths:
        print(f"          {path}")


def _print_contributor_summary(verdict: dict) -> None:
    """Print the Markdown a pull-request author reads first.

    Written for the job summary rather than for a log: a contributor needs to
    know in one sentence whether anything is wrong with *their change*.
    """
    fatal = [item for item in verdict.get("findings", []) if item.get("fatal")]
    maintainer = [item for item in fatal if _needs_maintainer(item)]
    # The verdict's own list is authoritative, but a finding carries its path
    # too, and a verdict written before that field existed still names them.
    paths = sorted(
        set(verdict.get("maintainer_action_paths") or [])
        | {item.get("path", "") for item in maintainer if item.get("path")}
    )
    if not fatal:
        print("### Provenance: passed")
        print("")
        print("Every changed path is covered by the trusted provenance authority.")
        return
    if maintainer and len(maintainer) == len(fatal):
        print(f"### Provenance: a maintainer admits {len(paths)} new file(s) -- nothing for you to do")
        print("")
        print(
            "These files need an entry in the project's protected provenance ledger, which is "
            "maintained outside this repository. No contributor can add that entry, and your "
            "change is not the problem. A maintainer admits the paths and this check passes. "
            "If you did not mean to add or edit one of them, say so in the pull request."
        )
        print("")
        for path in paths:
            print(f"- `{path}`")
        return
    print("### Provenance: this pull request has findings you can fix")
    print("")
    if paths:
        print(
            f"A maintainer will admit {len(paths)} of the listed file(s), but the remaining "
            f"findings below are about your change and need your attention:"
        )
    else:
        print("The findings below are about your change:")
    print("")
    for item in fatal:
        print(f"- `{item['code']}` on `{item['path']}`: {item['detail']}")


#: Finding codes a contributor cannot clear alone.  Exposed so the reporting
#: layer and its tests agree on one list rather than restating it per caller.
MAINTAINER_ACTION_CODES = frozenset({
    "TEST_RULE_REFUSED",
    "TRUSTED_PATH_MISSING",
    "TRUSTED_PATH_UNQUALIFIED",
    "TRUSTED_SCOPE_VIOLATION",
})


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Verify a candidate provenance ledger against external authority.")
    parser.add_argument("--repo", type=Path, default=Path.cwd(),
                        help="repository holding both the candidate and base objects")
    parser.add_argument("--candidate", default=None,
                        help="candidate commit-ish under verification (required unless --emit-authority-baseline)")
    parser.add_argument("--base", help="trusted base commit-ish supplying policy and prior ledger")
    parser.add_argument(
        "--explain-verdict", metavar="VERDICT_JSON", type=Path, default=None,
        help=(
            "print the pull-request-author summary for a verdict written by --json and exit; "
            "used by the hosted job summary so the plain-language explanation is the same "
            "text the report shows"
        ),
    )
    parser.add_argument("--trusted-ledger", type=Path,
                        help="external detailed implementation ledger; must be outside --repo")
    parser.add_argument(
        "--ephemeral", action="store_true",
        help=(
            "generate the candidate ledger and PUBLIC_EXPORT.json outside the repository from the trusted "
            "base baseline; any legacy candidate controls are comparison-only"
        ),
    )
    parser.add_argument(
        "--emit-authority-baseline", type=Path, default=None, metavar="OUT",
        help=(
            "write the public baseline envelope for --base, generated from --trusted-ledger alone, to OUT "
            "(outside --repo) and exit; pass it to a later run as --trusted-baseline"
        ),
    )
    parser.add_argument(
        "--trusted-baseline", type=Path, default=None,
        help=(
            "ephemeral mode: external public ledger baseline bound to --base and its policy; during the "
            "compatibility window this is an exact copy of the trusted base ledger"
        ),
    )
    parser.add_argument(
        "--trusted-candidate-policy", type=Path, default=None,
        help=(
            "ephemeral mode: external blessed candidate publication policy bytes; must be outside --repo "
            "and supplied with --policy-delta-authority"
        ),
    )
    parser.add_argument(
        "--policy-delta-authority", type=Path, default=None,
        help=(
            "ephemeral mode: external policy-delta authority; a V3 authority alone (it derives the "
            "candidate profile), a V1/V2 authority with --trusted-candidate-policy"
        ),
    )
    parser.add_argument(
        "--policy-delta-key", action="store_true",
        help=(
            "print the file name (sha256) of the V3 policy-delta authority that would approve the "
            "profile change from --base to --candidate, and exit; needs no trusted input"
        ),
    )
    parser.add_argument(
        "--policy-delta-key-v4", action="store_true",
        help=(
            "print the file name (sha256 of the selector) of the V4 policy-delta authority that would "
            "approve the profile change from --base to --candidate, and exit; reads the two profiles only"
        ),
    )
    parser.add_argument(
        "--policy-delta-key-v4-residual", action="store_true",
        help=(
            "print the V4 name of what the test-file class rule leaves of the profile change from "
            "--base to --candidate, or 'none' when the rule leaves nothing, and exit; reads both trees"
        ),
    )
    parser.add_argument("--workdir", type=Path, default=None,
                        help="scratch directory for trusted inputs; must be outside --repo")
    parser.add_argument(
        "--output-dir", type=Path, default=None,
        help="ephemeral mode: directory outside --repo for generated ledger/export and input scratch",
    )
    parser.add_argument("--json", type=Path, default=None, help="write the machine-readable verdict here")
    parser.add_argument("--show-debt", action="store_true", help="list every grandfathered ledger disagreement")
    parser.add_argument(
        "--require-immutable-revisions", action="store_true",
        help="refuse anything but full 40-hex commit SHAs for --candidate and --base",
    )
    parser.add_argument(
        "--require-reviewed-blobs", action="store_true",
        help=(
            "opt into the legacy exact-digest approval gate for implementation paths; "
            "normal verification uses trusted path authority"
        ),
    )
    parser.add_argument(
        "--authority-revision", default=None,
        help="the immutable revision the trusted ledger was read at; recorded in the verdict",
    )
    args = parser.parse_args(argv)

    if args.explain_verdict is not None:
        # A standalone explanation mode: the verdict already exists, and the
        # only question is who has to act on it.  Reading a verdict file is not
        # verification, so this never prints a verdict of its own.
        try:
            verdict = json.loads(args.explain_verdict.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as error:
            print(f"trusted provenance attestation: VERDICT_UNREADABLE: {error}", file=sys.stderr)
            return 2
        _print_contributor_summary(verdict)
        return 0

    # --base and --trusted-ledger are required for every verifying mode, and not
    # for --explain-verdict, which reads an existing verdict rather than
    # producing one. Enforced here so the explanation mode stays a single
    # command with no inputs a contributor does not have.
    key_flags = {
        "--policy-delta-key": (args.policy_delta_key, policy_delta_key),
        "--policy-delta-key-v4": (args.policy_delta_key_v4, policy_delta_key_v4),
        "--policy-delta-key-v4-residual": (args.policy_delta_key_v4_residual, policy_delta_key_v4_residual),
    }
    chosen = [flag for flag, (given, _key_of) in key_flags.items() if given]
    if chosen:
        # Selection only: reads the two profiles (and, for V3 and the residual V4 name, the trees'
        # blobs) from Git objects.
        if len(chosen) > 1:
            parser.error("pass one of " + ", ".join(key_flags))
        flag = chosen[0]
        if args.base is None or args.candidate is None:
            parser.error(f"{flag} needs --base and --candidate")
        key_of = key_flags[flag][1]
        try:
            print(key_of(repo=args.repo, base_rev=args.base, candidate_rev=args.candidate))
        except VerifyError as error:
            print(f"trusted provenance attestation: {error.code}: {error}", file=sys.stderr)
            return 2
        return 0

    for name, value in (("--base", args.base), ("--trusted-ledger", args.trusted_ledger)):
        if value is None:
            parser.error(f"the following arguments are required: {name}")

    try:
        if args.emit_authority_baseline is not None:
            if args.candidate is not None or args.ephemeral:
                raise VerifyError(
                    "BASELINE_ARGUMENT_CONFLICT",
                    "--emit-authority-baseline takes only --repo, --base, --trusted-ledger and --workdir",
                )
            out = args.emit_authority_baseline
            if _path_is_within(out.parent if not out.exists() else out, args.repo):
                raise VerifyError(
                    "OUTPUT_CANDIDATE_CONTROLLED",
                    "the emitted baseline must live outside the repository under verification",
                )
            with tempfile.TemporaryDirectory(prefix="nakagawa-baseline-") as scratch:
                envelope = generate_authority_baseline(
                    repo=args.repo, base_rev=args.base, trusted_ledger=args.trusted_ledger,
                    workdir=args.workdir or Path(scratch),
                )
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(envelope)
            print(f"authority baseline for {args.base}: sha256 {hashlib.sha256(envelope).hexdigest()}")
            return 0
        if args.candidate is None:
            raise VerifyError("CANDIDATE_REQUIRED", "--candidate is required")
        if not args.ephemeral and (
            args.trusted_candidate_policy is not None or args.policy_delta_authority is not None
        ):
            raise VerifyError(
                "POLICY_DELTA_ARGUMENT_REJECTED",
                "--trusted-candidate-policy and --policy-delta-authority belong to --ephemeral mode only",
            )
        if args.ephemeral:
            if args.trusted_baseline is None:
                raise VerifyError("TRUSTED_BASELINE_REQUIRED", "--ephemeral requires --trusted-baseline")
            if args.workdir is not None and args.output_dir is not None:
                raise VerifyError("OUTPUT_ARGUMENT_CONFLICT", "--workdir and --output-dir cannot be combined in ephemeral mode")
            output_dir = args.output_dir or args.workdir
            if output_dir is None:
                with tempfile.TemporaryDirectory(prefix="nakagawa-provenance-") as temporary:
                    verdict = verify_ephemeral(
                        repo=args.repo,
                        candidate_rev=args.candidate,
                        base_rev=args.base,
                        trusted_ledger=args.trusted_ledger,
                        trusted_baseline=args.trusted_baseline,
                        output_dir=Path(temporary),
                        trusted_candidate_policy=args.trusted_candidate_policy,
                        policy_delta_authority=args.policy_delta_authority,
                        require_immutable_revisions=args.require_immutable_revisions,
                        authority_revision=args.authority_revision,
                        require_exact_blob_approvals=args.require_reviewed_blobs,
                    )
                    if args.json is not None:
                        args.json.parent.mkdir(parents=True, exist_ok=True)
                        args.json.write_text(json.dumps(verdict, indent=2) + "\n", encoding="utf-8", newline="\n")
                    _print_report(verdict, show_debt=args.show_debt)
                    return 0 if verdict["verdict"] == "pass" else 1
            verdict = verify_ephemeral(
                repo=args.repo,
                candidate_rev=args.candidate,
                base_rev=args.base,
                trusted_ledger=args.trusted_ledger,
                trusted_baseline=args.trusted_baseline,
                output_dir=output_dir,
                trusted_candidate_policy=args.trusted_candidate_policy,
                policy_delta_authority=args.policy_delta_authority,
                require_immutable_revisions=args.require_immutable_revisions,
                authority_revision=args.authority_revision,
                require_exact_blob_approvals=args.require_reviewed_blobs,
            )
        else:
            # Without --workdir the scratch is a temporary directory, never the trusted
            # ledger's own folder: it holds candidate policy bytes that must not be left
            # beside the private authority.
            with contextlib.ExitStack() as scratch:
                workdir = args.workdir or Path(
                    scratch.enter_context(tempfile.TemporaryDirectory(prefix="nakagawa-provenance-")))
                verdict = verify(
                    repo=args.repo,
                    candidate_rev=args.candidate,
                    base_rev=args.base,
                    trusted_ledger=args.trusted_ledger,
                    workdir=workdir,
                    require_immutable_revisions=args.require_immutable_revisions,
                    authority_revision=args.authority_revision,
                    require_exact_blob_approvals=args.require_reviewed_blobs,
                )
    except VerifyError as error:
        print(f"trusted provenance attestation: {error.code}: {error}", file=sys.stderr)
        return 2
    if args.json is not None:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(verdict, indent=2) + "\n", encoding="utf-8", newline="\n")
    _print_report(verdict, show_debt=args.show_debt)
    return 0 if verdict["verdict"] == "pass" else 1


if __name__ == "__main__":
    raise SystemExit(main())
