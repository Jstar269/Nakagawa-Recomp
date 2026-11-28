#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Admit new public paths with one command or a batch.

Adding a public path used to be a manual ritual in five steps, and each skipped
or misordered step failed with its own code (``CANDIDATE_TREE_STALE``,
``ADMISSION_CLASS_MISMATCH``, ``REFRESH_NEW_PATH_REQUIRES_ADMISSION``,
``TRUSTED_BASE_NOT_ANCESTOR``)::

    python tools/admit_paths.py <pr-worktree> <path> [<path> ...] \\
        --approval-basis "Owner request of <date>: ..." --private-repo <authority checkout>

    python tools/admit_paths.py --batch admissions.json --base <shared-base> \\
        --private-repo <authority checkout>

    python tools/admit_paths.py --merge-profile <worktree>

    python tools/admit_paths.py --policy-delta <pr-worktree> \\
        --approval-basis "Owner decision of <date>: ..." --private-repo <authority checkout>

    python tools/admit_paths.py --compose-v4 <batch-worktree> --base <main> \\
        --components <key> <key> [<key> ...] --private-repo <authority checkout>

``--policy-delta`` issues only the policy delta for a profile change that adds
no path: removed paths, exclude-list changes, and rule changes (bound to each
changed field's exact before and after values).

Every policy delta it writes is a V4 authority: it records only what the pull
request changes in the profile -- each added path with its origin claim, the
removed paths, the exclude-list changes and the rule changes -- under
``docs/provenance/policy-deltas-v4/<sha256 of its selector>.json``. It is not
bound to the base profile's bytes (#1673), so it stays valid when another
path-adding pull request lands first, and any landing order works.

``--compose-v4`` is for a landing batch that carries several pull requests with
profile changes. The attestation looks up one V4 delta, named after the
batch's whole change from ``--base`` to the worktree's ``HEAD``; this writes
the union of the pull requests' admitted V4 deltas under that name. Like
``--rekey`` it records no new decision, only the component names, and it
refuses unless the components are disjoint, cover the batch's change exactly,
still carry each added path's current trusted claim, and their union equals the
delta derived from the two profiles byte for byte.

An added path's origin claim is what the trusted record says about it: the
public class, the record id, and the record's classification, upstream,
upstream revision and upstream licence. A path bound to its claim (the default)
may be edited after its admission -- a hook trimming a blank line, a type
annotation -- with no new admission, as long as the record still says the same.
A path bound to its bytes (``--binding bytes``; the default for a
``third_party`` origin, a file imported byte-identical from an upstream
revision) keeps its exact SHA-256: changing it needs a new admission that
records it as a LOCAL DELTA (``--binding claim``). A binary file, a path under
``assets/vfpu/`` and a path the release manifest waives are always bound to
their bytes: the publication audit holds such bytes only to the pull request's
own pin, so the admission is the decision about them.

The command does the mechanical parts and nothing else:

1. checks the committed paths against the byte-rewriting pre-commit hooks'
   rules (``REWRITING_HOOKS``: trailing whitespace, final newline, line
   endings, byte-order mark) in pure Python, with the exclusions of the trusted
   base's ``.pre-commit-config.yaml``, and refuses if a hook would change a
   byte, so the next commit cannot quietly edit what was just admitted. Nothing
   from the pull request is executed;
2. reads each path's exact committed bytes from the pull request's ``HEAD``;
3. derives each path's classification with the gate's own classifier
   (``provenance_ledger``); an implementation path needs an exact record that
   already exists in the private ``IMPLEMENTATION_PROVENANCE.json`` -- this
   command never writes one;
4. writes the private records under ``docs/provenance/`` in the authority
   checkout: each admission has its own document and V4 policy delta, then
   commits only those files locally. ``--batch`` accepts two or more
   independent PR entries and writes one admission and one V4 delta per PR,
   valid in any landing order, with no batch-size cap;
5. builds a clean candidate commit holding only the base, the new paths and
   their profile entries, runs ``admit-new-reviewed`` on it, and commits the
   generated controls on a local ``admit/<slug>-<date>`` branch, which shows
   the admitted result; the pull request does not need to merge it;
6. prints exactly what is left: the private push and one refresh on the pull
   request's branch, which finds the V4 delta beside the trusted ledger.

``--rekey`` is only for a pull request admitted before V4 deltas existed: a V3 delta
binds every added path to its bytes, and a nested V1/V2 delta expires when
another path-adding pull request lands first. It reuses the admission already
recorded for exactly these paths (with the recorded bytes for a byte-bound
path), records no new decision, and writes the V4 delta, so no later edit or
landing needs another re-key. ``--batch-resume`` does the same for a list of
entries. A V4 admission never needs it, whatever lands first.

Run ``--merge-profile`` when Git conflicts on the profile, ledger or export. It
writes and stages the three-way merge of the profile's path lists and of the
ledger's entries, and the export for the merged profile, so the merge commit
passes the commit-stage publication audit; the refresh after it regenerates both
controls. It reads the sides from the index stages, so it works in a merge, a
squash merge, a cherry-pick or a rebase.

It pushes nothing unless ``--push`` is given, and then only the private
``main``. The approval basis is the human decision and is taken verbatim from
the caller; the command never invents one, a record, an identity, or a
``Signed-off-by:`` trailer.
"""

from __future__ import annotations

import argparse
from collections.abc import Callable
import datetime
import functools
import hashlib
import importlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import subprocess
import sys
import tempfile
from typing import TypedDict, cast

TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))

import provenance_attest_verify as verifier  # noqa: E402
import provenance_ledger  # noqa: E402
from provenance_ledger import RefreshError  # noqa: E402
import public_export  # noqa: E402
from publication_policy import load_policy  # noqa: E402
import publish_audit  # noqa: E402

POLICY = "assets/public_source_profile.json"
RELEASE_MANIFEST = "assets/release_manifest.json"
EXPORT = "PUBLIC_EXPORT.json"
LEDGER = "assets/public_provenance_ledger.json"
TRUSTED_LEDGER = "docs/provenance/IMPLEMENTATION_PROVENANCE.json"
ADMISSIONS = "docs/provenance/admissions"
#: Nested and flat V1/V2 deltas from before #1673; the attestation still reads them, nothing writes them.
POLICY_DELTAS = "docs/provenance/policy-deltas"
#: Byte-bound V3 deltas from before V4; the attestation still reads them, ``--rekey`` replaces them.
POLICY_DELTAS_V3 = provenance_ledger.POLICY_DELTA_V3_DIR
POLICY_DELTAS_V4 = provenance_ledger.POLICY_DELTA_V4_DIR
PRE_COMMIT_CONFIG = ".pre-commit-config.yaml"
#: The pre-commit hooks that rewrite file bytes, each checked in pure Python on the committed
#: paths before anything is read or pinned (``check_rewriting_hooks``). Nothing from the pull
#: request runs: its hook definitions and any module it ships are never executed.
REWRITING_HOOKS = ("trailing-whitespace", "end-of-file-fixer", "mixed-line-ending", "fix-byte-order-marker")
#: The bytes ``identify`` (pre-commit's file typing) accepts as text in its content test. For
#: the hooks that test decides only when the file name gives no ``text`` or ``binary`` tag: a
#: ``.txt`` file is text, and the text hooks rewrite it, whatever its first 1024 bytes hold
#: (``hook_file_is_text``). The line-ending rule also applies it whatever the name says, since
#: Git's normalization does not follow ``identify``'s names (``rewriting_hook_findings``).
_TEXT_BYTES = bytes(sorted({7, 8, 9, 10, 11, 12, 13, 27} | set(range(0x20, 0x100)) - {0x7F}))
#: The exclusion of a hook that is declared without one.
_NO_EXCLUSION = re.compile(r"(?!)")

#: Variables that would point a Git command at a different repository or index.
#: Identity and configuration are kept: commits are the operator's own.
_REPOSITORY_VARIABLES = (
    "GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY",
    "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_COMMON_DIR", "GIT_NAMESPACE",
)


class AdmitError(RuntimeError):
    def __init__(self, code: str, message: str) -> None:
        super().__init__(message)
        self.code = code


class RemainingStepsInput(TypedDict):
    paths: list[str]
    pushed: bool
    pr_worktree: Path
    authority_root: Path


class AdmissionResult(RemainingStepsInput):
    statements: list[dict[str, object]]
    base: str
    candidate_commit: str
    candidate_tree: str
    admission_commit: str
    admit_branch: str
    candidate_policy_sha256: str
    policy_delta_record: str
    records: list[str]
    record_bytes: dict[str, bytes]
    replaceable: frozenset[str]
    private_commit: str
    ledger: bytes
    slug: str
    date: str
    rekey: bool


def _git(repo: Path, *args: str, stdin: bytes | None = None) -> bytes:
    env = {key: value for key, value in os.environ.items() if key not in _REPOSITORY_VARIABLES}
    result = subprocess.run(
        ["git", *args], cwd=repo, env=env, input=stdin, capture_output=True, check=False,
    )
    if result.returncode:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        raise AdmitError("GIT_ERROR", detail or f"git {' '.join(args)} failed")
    return result.stdout


def _text(repo: Path, *args: str) -> str:
    return _git(repo, *args).decode("utf-8").strip()


def _canonical(document: dict) -> bytes:
    """The byte form of every private authority record: sorted keys, LF, final newline."""
    return (json.dumps(document, indent=2, sort_keys=True, ensure_ascii=False) + "\n").encode("utf-8")


def _canonical_profile_bytes(document: dict) -> bytes:
    """Serialize a profile in the one canonical form (``provenance_ledger.canonical_profile_bytes``)."""
    try:
        returned: bytes = provenance_ledger.canonical_profile_bytes(document)
        return returned
    except ValueError as error:
        raise AdmitError("POLICY_PROFILE_INVALID", str(error)) from error


def _candidate_policy(base_policy: bytes, added_paths: set[str]) -> tuple[bytes, dict]:
    """Build the canonical profile for a base profile plus exact included paths."""
    try:
        document = json.loads(base_policy.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise AdmitError("POLICY_PROFILE_INVALID", f"cannot read base profile JSON: {error}") from error
    if not isinstance(document, dict):
        raise AdmitError("POLICY_PROFILE_INVALID", "base profile must be a JSON object")
    includes = document.get("include_paths")
    if not isinstance(includes, list) or not all(isinstance(path, str) for path in includes):
        raise AdmitError("POLICY_PROFILE_INVALID", "profile include_paths must be a list of strings")
    candidate = dict(document)
    candidate["include_paths"] = sorted(set(includes) | set(added_paths))
    raw = _canonical_profile_bytes(candidate)
    return raw, candidate


def policy_delta_authority(
    baseline_policy: bytes, candidate_policy: bytes, added: dict[str, dict] | None = None,
) -> tuple[str, bytes, dict]:
    """Return ``(record path, authority bytes, derived delta)`` for the V4 authority of a profile change.

    ``added`` maps each added path to ``{"sha256", "binding", "claim"}``: the digest of its
    admitted bytes, ``"claim"`` or ``"bytes"``, and its ``provenance_ledger.admission_claim``. The
    record path is ``policy-deltas-v4/<sha256 of the selector>.json``, the name the attestation
    derives from the same two profiles alone.
    """
    try:
        baseline_document = json.loads(baseline_policy.decode("utf-8"))
        candidate_document = json.loads(candidate_policy.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise AdmitError("POLICY_PROFILE_INVALID", f"cannot read policy JSON: {error}") from error
    delta = provenance_ledger._classify_policy_delta(baseline_document, candidate_document)
    added = added or {}
    try:
        document = provenance_ledger.derive_policy_delta_v4(
            baseline_document, candidate_document,
            digest_of=lambda path: added[path]["sha256"] if path in added else None,
            claim_of=lambda path: added[path]["claim"],
            binding_of=lambda path: added[path]["binding"],
        )
        key = provenance_ledger.policy_delta_v4_key(baseline_document, candidate_document)
    except RefreshError as error:
        raise AdmitError(error.code, str(error)) from error
    authority = provenance_ledger.policy_delta_v3_bytes(document)
    return f"{POLICY_DELTAS_V4}/{key}.json", authority, delta


def _policy_delta_records(
    baseline_policy: bytes, candidate_policy: bytes, added_paths: list[str], added: dict[str, dict],
) -> tuple[str, bytes]:
    """Return the record path and exact bytes of the V4 delta that adds exactly ``added_paths``."""
    record, authority, delta = policy_delta_authority(baseline_policy, candidate_policy, added)
    if delta["include_added"] != sorted(added_paths) or any(
        delta[key] for key in ("include_removed", "exclude_added", "exclude_removed", "rule_changes")
    ):
        raise AdmitError("POLICY_DELTA_UNEXPECTED", f"the derived policy delta is not exactly the new paths: {delta}")
    return record, authority


def _blob(repo: Path, rev: str, path: str) -> tuple[str, str]:
    """Return ``(mode, blob sha)`` for ``path`` at ``rev``, or refuse a non-blob."""
    listing = _git(repo, "ls-tree", "-z", rev, "--", path).decode("utf-8")
    entry = listing.rstrip("\0")
    if not entry or "\0" in entry:
        raise AdmitError("ADMIT_PATH_MISSING", f"{path} is not committed at the pull request HEAD")
    meta, _, listed = entry.partition("\t")
    mode, kind, sha = meta.split()
    if kind != "blob" or listed != path or mode not in ("100644", "100755"):
        raise AdmitError("ADMIT_PATH_NOT_FILE", f"{path} is not a regular file at the pull request HEAD")
    return mode, sha


def _yaml_scalar(lines: list[str], index: int, indent: int, rest: str) -> tuple[str, int]:
    """The scalar value starting at ``rest`` on line ``index`` and the next line to read.

    Reads only the forms a hook ``exclude`` takes in practice: a plain, single-quoted or
    escape-free double-quoted one-line scalar, or a ``|``/``>`` block (with ``-`` chomping).
    Anything else is refused, so an unexpected form cannot silently widen an exclusion.
    """
    rest = rest.strip()
    if rest in ("|", "|-", ">", ">-"):
        block = []
        index += 1
        while index < len(lines) and (not lines[index].strip() or len(lines[index]) - len(lines[index].lstrip()) > indent):
            block.append(lines[index].strip())
            index += 1
        while block and not block[-1]:
            block.pop()
        return ("\n" if rest.startswith("|") else " ").join(block), index
    if rest.startswith("'"):
        if len(rest) < 2 or not rest.endswith("'"):
            raise ValueError("unterminated single-quoted scalar")
        return rest[1:-1].replace("''", "'"), index + 1
    if rest.startswith('"'):
        if len(rest) < 2 or not rest.endswith('"') or "\\" in rest:
            raise ValueError("double-quoted scalars with escapes are not read")
        return rest[1:-1], index + 1
    if not rest or rest[0] in "[{&*!%@`":
        raise ValueError(f"unsupported scalar {rest!r}")
    return rest.split(" #", 1)[0].strip(), index + 1


def rewriting_hook_exclusions(config: str) -> tuple[re.Pattern[str] | None, dict[str, re.Pattern[str]]]:
    """The top-level ``exclude`` and, for each ``REWRITING_HOOKS`` hook ``config`` declares, its own ``exclude``.

    A declared hook without an ``exclude`` maps to a pattern that matches nothing. ``config`` is the trusted base's ``.pre-commit-config.yaml``, never the pull request's.
    Raises ``AdmitError("ADMIT_HOOKS_CONFIG_INVALID")`` for a form this reader does not
    understand, an invalid pattern, or a rewriting hook declared twice. A hook counts as
    declared only from a list item whose first key is ``id`` (``- id: trailing-whitespace``);
    one that is not, and so would be skipped as undeclared, is refused the same way when
    ``config`` could still name it in another form pre-commit reads:

    * its id appears anywhere in the text, comments included (``id`` as a later key, a flow
      sequence, a quoted key, ``id :``, or a mention in a comment, which also refuses);
    * any line holds both a double quote and a backslash, since only a double-quoted escape
      (``\\x2d``, ``\\u002d``, an escaped line break) can spell an id without its literal text.

    The search is skipped for an id the reader did declare: a second declaration of it in an
    unread form is not detected (as before this check existed).
    """
    lines = config.splitlines()
    top: re.Pattern[str] | None = None
    hooks: dict[str, re.Pattern[str]] = {}
    seen: set[str] = set()
    hook: str | None = None
    hook_indent = -1
    index = 0
    try:
        while index < len(lines):
            line = lines[index]
            indent = len(line) - len(line.lstrip())
            item = re.match(r"\s*-\s+id:\s*(.*)$", line)
            if item:
                hook_id, _ = _yaml_scalar(lines, index, indent, item.group(1))
                hook, hook_indent = hook_id, indent
                if hook in REWRITING_HOOKS:
                    if hook in seen:
                        raise ValueError(f"{hook} is declared twice")
                    seen.add(hook)
                    hooks[hook] = _NO_EXCLUSION
                index += 1
                continue
            if hook is not None and line.strip() and not line.lstrip().startswith("#") and indent <= hook_indent:
                hook = None
            key = re.match(r"\s*exclude:\s*(.*)$", line)
            if key:
                value, index = _yaml_scalar(lines, index, indent, key.group(1))
                if indent == 0:
                    top = re.compile(value)
                elif hook in REWRITING_HOOKS and indent == hook_indent + 2:
                    hooks[hook] = re.compile(value)
                continue
            index += 1
        undeclared = [hook_id for hook_id in REWRITING_HOOKS if hook_id not in hooks]
        for hook_id in undeclared:
            if re.search(rf"(?<![\w-]){re.escape(hook_id)}(?![\w-])", config):
                raise ValueError(
                    f"it names {hook_id}, but not as a declaration this reader reads "
                    f"(a list item whose first key is id: `- id: {hook_id}`)"
                )
        if undeclared:
            for number, line in enumerate(lines, 1):
                if '"' in line and "\\" in line:
                    raise ValueError(
                        f"line {number} holds a double quote and a backslash, so an escape could name "
                        f"{', '.join(undeclared)}, which it does not declare as `- id: <hook>`"
                    )
    except (ValueError, re.error) as error:
        raise AdmitError(
            "ADMIT_HOOKS_CONFIG_INVALID", f"cannot read the trusted base's {PRE_COMMIT_CONFIG}: {error}",
        ) from None
    return top, hooks


def _identify_filename_tags(path: str) -> set[str] | None:
    """``identify.identify.tags_from_filename(path)``, or ``None`` when ``identify`` is not installed.

    ``identify`` is the pre-commit dependency that types files for the hooks (CI pins it with
    pre-commit). It is the operator's installed package, never anything from the pull request.
    """
    try:
        module = importlib.import_module("identify.identify")
    except ImportError:
        return None
    tags: set[str] = set(module.tags_from_filename(PurePosixPath(path).name))
    return tags


def hook_file_is_text(path: str, data: bytes) -> bool:
    """Whether pre-commit types ``path`` (with blob ``data``) as text, so the ``types: [text]`` hooks run on it.

    As ``identify.tags_from_path`` does: the tags from the file name first (``.txt``, ``.c`` and
    ``.json`` are text, ``.png`` is binary), and the content test on the first 1024 bytes only
    when the name gives neither. Without ``identify`` installed a text-looking file is checked
    as text, which can only refuse more, and a binary-looking one is refused by name
    (``ADMIT_HOOKS_TYPING_UNAVAILABLE``): its name could still make the hooks rewrite it.
    """
    looks_text = not data[:1024].translate(None, _TEXT_BYTES)
    tags = _identify_filename_tags(path)
    if tags is None:
        if looks_text:
            return True
        raise AdmitError(
            "ADMIT_HOOKS_TYPING_UNAVAILABLE",
            f"{path} looks binary, but pre-commit types files by name first and `identify` (the "
            "pre-commit dependency that does it) is not installed; install pre-commit, then admit",
        )
    if "text" in tags:
        return True
    if "binary" in tags:
        return False
    return looks_text


def rewriting_hook_findings(data: bytes, path: str) -> dict[str, str]:
    """What each ``REWRITING_HOOKS`` hook would change in ``data`` at ``path``, by hook (empty: nothing).

    The same rules as the pinned pre-commit-hooks: trailing whitespace (``bytes.rstrip()``
    before each line ending), exactly one line ending at the end of a non-empty file, LF
    line endings only (``.gitattributes`` stores text as LF), and no UTF-8 byte-order mark.
    A file pre-commit types as binary (``hook_file_is_text``) is left alone by the hooks. The
    line-ending finding is also made for such a file when its content passes the content test:
    Git, not pre-commit, normalizes line endings, and Git types a file by its attributes and
    content, never by ``identify``'s name table (``check_rewriting_hooks`` labels it so).
    """
    hook_text = hook_file_is_text(path, data)
    found: dict[str, str] = {}
    if hook_text:
        for number, line in enumerate(data.split(b"\n"), 1):
            body = line[:-1] if line.endswith(b"\r") else line
            if body != body.rstrip():
                found["trailing-whitespace"] = f"trailing whitespace on line {number}"
                break
        if data:
            body = data.rstrip(b"\r\n")
            tail = data[len(body):]
            if not body:
                found["end-of-file-fixer"] = "only line endings (the hook empties the file)"
            elif tail not in (b"\n", b"\r\n"):
                found["end-of-file-fixer"] = (
                    "no line ending at the end of the file" if not tail else "more than one line ending at the end of the file"
                )
    if b"\r" in data and (hook_text or not data[:1024].translate(None, _TEXT_BYTES)):
        found["mixed-line-ending"] = "CRLF or CR line endings (the repository stores text with LF)"
    if hook_text and data.startswith(b"\xef\xbb\xbf"):
        found["fix-byte-order-marker"] = "a UTF-8 byte-order mark"
    return found


def check_rewriting_hooks(pr: Path, base: str, head: str, paths: list[str]) -> list[str]:
    """Refuse unless the byte-rewriting hooks would leave every committed path unchanged.

    The ``REWRITING_HOOKS`` rules run in pure Python on each path's blob at ``head``, honouring
    the trusted ``base``'s ``.pre-commit-config.yaml``: only the hooks it declares, with their
    exclusions (top-level and per hook), plus the LF rule for a path the base's
    ``.gitattributes`` does not mark ``-text`` and that is text by its content (whatever its
    name) or by pre-commit's typing.
    When the base has no configuration, all four rules apply with no exclusion. Nothing is
    checked out and nothing
    from the pull request is executed: a candidate ``.pre-commit-config.yaml``, a planted
    ``pre_commit`` module or a redefined local hook has no effect. Returns the hooks checked.
    """
    try:
        config = _git(pr, "cat-file", "blob", f"{base}:{PRE_COMMIT_CONFIG}").decode("utf-8")
    except AdmitError:
        config = ""
    except UnicodeDecodeError:
        raise AdmitError(
            "ADMIT_HOOKS_CONFIG_INVALID", f"the trusted base's {PRE_COMMIT_CONFIG} is not UTF-8",
        ) from None
    top, excluded = rewriting_hook_exclusions(config)
    # Git stores a file the base's .gitattributes marks -text (or binary) as it is, so its line
    # endings are only rewritten when the base configures mixed-line-ending itself.
    attributes = _git(pr, "check-attr", "-z", f"--source={base}", "text", "--", *paths).split(b"\0")
    verbatim = {
        attributes[index].decode("utf-8")
        for index in range(0, len(attributes) - 2, 3)
        if attributes[index + 2] == b"unset"
    }
    problems = []
    for path in paths:
        if top is not None and top.search(path):
            continue
        data = _git(pr, "cat-file", "blob", f"{head}:{path}")
        findings = rewriting_hook_findings(data, path)
        hook_text = hook_file_is_text(path, data)
        for hook, problem in findings.items():
            if hook in excluded and excluded[hook].search(path):
                continue
            if hook == "mixed-line-ending":
                # The hook rewrites a file pre-commit types as text, -text or not. Git rewrites
                # CRLF in a path the base does not mark -text, whatever its name: such a CRLF
                # stays refused without the hook (a name identify types binary included).
                hook_runs = hook_text and (not config or hook in excluded)
                if path in verbatim and not (hook_text and hook in excluded):
                    continue
                if not hook_runs:
                    problems.append(f"{path}: {problem} (Git text normalization; convert it to LF)")
                    continue
            elif config and hook not in excluded:
                # A hook the trusted configuration does not declare never runs.
                continue
            problems.append(f"{path}: {problem} ({hook})")
    if problems:
        raise AdmitError(
            "ADMIT_HOOKS_WOULD_REWRITE",
            "the next commit's pre-commit hooks or Git's line-ending normalization would rewrite these "
            "committed files, so an admission now would not survive it:\n  " + "\n  ".join(problems)
            + "\nFix them on the pull request branch (its author can run "
            f"`python -m pre_commit run --files {' '.join(paths)}`), commit, then admit",
        )
    return list(REWRITING_HOOKS)


def default_slug(branch: str, paths: list[str]) -> str:
    """``docs/recomp-fyi-listing-20261022`` -> ``recomp-fyi-listing``."""
    name = branch.rsplit("/", 1)[-1] if branch else ""
    name = re.sub(r"-(\d{8}|\d{4}-\d{2}-\d{2})$", "", name)
    if not name:
        name = PurePosixPath(paths[0]).name.lstrip(".")
    slug = re.sub(r"[^a-z0-9]+", "-", name.lower()).strip("-")
    if not slug:
        raise AdmitError("ADMIT_SLUG_REQUIRED", "cannot derive a record name; pass --slug")
    return slug


def classify(
    paths: list[str], records: dict[str, dict], origins: dict[str, dict], *, require_origin: bool = True,
) -> list[dict]:
    """Derive one admission statement per path with the gate's own classifier.

    Deterministic material (documentation, configuration, metadata, data
    fixtures) takes the class the path rule derives and carries no record id.
    Executable or security-sensitive paths, and anything the path rule cannot
    classify, need an exact trusted record; the statement then cites it and
    carries the reviewer's origin metadata.
    """
    statements = []
    for path in paths:
        derived, _ = provenance_ledger._class_for(path, None)
        if not provenance_ledger.admission_requires_implementation(path) and derived != "unresolved":
            statements.append({"path": path, "classification": derived})
            continue
        record = records.get(path)
        if record is None:
            raise AdmitError(
                "PROVENANCE_UNRESOLVED",
                f"{path} needs an exact record in the private {TRUSTED_LEDGER} before it can be admitted; "
                "this command never writes one",
            )
        classification, _ = provenance_ledger._refresh_class_for(path, record)
        if classification not in provenance_ledger.REFRESHABLE_CLASSES:
            raise AdmitError(
                "ADMISSION_CLASS_MISMATCH",
                f"the trusted record {record['id']!r} gives {path} the unadmittable class {classification!r}",
            )
        statement = {"path": path, "classification": classification, "record_id": record["id"]}
        if not require_origin:
            statements.append(statement)
            continue
        origin = origins.get(path, {})
        missing = [key for key in ("origin_kind", "origin", "license") if not origin.get(key)]
        if missing:
            raise AdmitError(
                "ADMISSION_AUTHORITY_INCOMPLETE",
                f"{path} is an implementation path: pass {', '.join('--' + key.replace('_', '-') for key in missing)}"
                " (or --origin-json)",
            )
        if origin["origin_kind"] not in provenance_ledger.ADMISSION_ORIGIN_KINDS:
            raise AdmitError(
                "ADMISSION_AUTHORITY_INCOMPLETE",
                f"origin kind must be one of {sorted(provenance_ledger.ADMISSION_ORIGIN_KINDS)}",
            )
        statements.append({
            **statement,
            "origin_kind": origin["origin_kind"], "origin": origin["origin"], "license": origin["license"],
        })
    return statements


def statement_binding(statement: dict) -> str:
    """How an admission statement binds its path: as recorded, else ``bytes`` for a ``third_party`` origin.

    Admissions written before V4 record no binding. A ``third_party`` origin is a file imported
    from an upstream revision, so it stays bound to its bytes unless a reviewer recorded it as a
    LOCAL DELTA (``"claim"``); every other origin is bound to its claim.
    """
    binding = statement.get("binding")
    if binding is None:
        return "bytes" if statement.get("origin_kind") == "third_party" else "claim"
    if binding not in provenance_ledger.POLICY_DELTA_BINDINGS:
        raise AdmitError(
            "ADMISSION_BINDING_INVALID",
            f"{statement.get('path')}: binding must be one of {list(provenance_ledger.POLICY_DELTA_BINDINGS)}",
        )
    return str(binding)


def find_admission(authority_root: Path, statements: list[dict], digests: dict[str, str]) -> Path:
    """The one existing admission that already decided exactly these paths (and bytes, where bound).

    Re-keying reuses that decision for a new base; it never makes a new one, so
    a path set that no admission names is refused. An admission whose paths and
    bytes both match is preferred. Otherwise a path bound to its claim may carry
    new bytes -- that is what claim binding means -- while a path bound to its
    bytes (a byte-identical import) must still carry the recorded ones. The
    recorded classes are the decision and are reused as recorded: a reviewer may
    have admitted a path under a stricter class than the path rule derives today
    (for example an upstream licence file recorded as upstream_derived with its
    import record), and that must not block a re-key (2026-10-22, the Clay
    admission). Several admissions of the same paths (a re-admission after an
    edit, before V4) are one decision when they agree on everything but the
    digests and the approval wording; the newest is reused.
    """
    wanted_paths = sorted(statement["path"] for statement in statements)
    exact, by_claim = [], []
    for candidate in sorted((authority_root / ADMISSIONS).glob("*.json")):
        try:
            document = json.loads(candidate.read_text(encoding="utf-8"))
            recorded = document["reviewed_new_paths"]
            named = sorted(statement["path"] for statement in recorded)
        except (ValueError, KeyError, TypeError):
            continue
        if document.get("kind") != provenance_ledger.ADMISSION_KIND or named != wanted_paths:
            continue
        if all(statement.get("sha256") == digests[statement["path"]] for statement in recorded):
            exact.append(candidate)
        elif all(
            statement_binding(statement) == "claim" or statement.get("sha256") == digests[statement["path"]]
            for statement in recorded
        ):
            by_claim.append(candidate)
    matches = exact or by_claim

    def decision(path: Path) -> list:
        return sorted(
            json.dumps({key: value for key, value in statement.items() if key != "sha256"}, sort_keys=True)
            for statement in json.loads(path.read_text(encoding="utf-8"))["reviewed_new_paths"]
        )
    if not matches:
        raise AdmitError(
            "REKEY_ADMISSION_MISSING",
            "--rekey needs an existing admission naming exactly these paths, with the recorded bytes for "
            "every byte-identical import; found none",
        )
    if len(matches) > 1 and len({json.dumps(decision(match)) for match in matches}) > 1:
        raise AdmitError(
            "REKEY_ADMISSION_AMBIGUOUS",
            f"--rekey found {len(matches)} admissions of these paths that record different decisions: "
            + ", ".join(match.name for match in matches),
        )
    return matches[-1]


def build_records(
    *,
    base_policy: bytes,
    paths: list[str],
    digests: dict[str, str],
    statements: list[dict],
    approval_basis: str,
    records: dict[str, dict],
) -> tuple[bytes, str, bytes, bytes]:
    """Return ``(candidate policy, V4 record path, V4 authority, admission)``.

    ``records`` is the private ledger's exact-path record map; each path's origin claim is
    derived from it with the gate's own ``admission_claim``.
    """
    candidate_policy, _candidate_document = _candidate_policy(base_policy, set(paths))
    by_path = {statement["path"]: statement for statement in statements}
    try:
        added = {
            path: {
                "sha256": digests[path],
                "binding": statement_binding(by_path[path]),
                "claim": provenance_ledger.admission_claim(path, records.get(path)),
            }
            for path in paths
        }
    except RefreshError as error:
        raise AdmitError(error.code, str(error)) from error
    delta_record, authority = _policy_delta_records(base_policy, candidate_policy, paths, added)
    admission = _canonical({
        "approval_basis": approval_basis,
        "kind": provenance_ledger.ADMISSION_KIND,
        "reviewed_new_paths": [
            {**statement, "sha256": digests[statement["path"]]}
            for statement in sorted(statements, key=lambda statement: statement["path"])
        ],
        "schema_version": provenance_ledger.ADMISSION_SCHEMA_VERSION,
    })
    return candidate_policy, delta_record, authority, admission


def _control_export(candidate: Path, policy_bytes: bytes) -> bytes:
    """The committed ``PUBLIC_EXPORT.json`` control for the candidate index (``policy_sync --regen-export``)."""
    with tempfile.TemporaryDirectory(prefix="nakagawa-admit-export-") as scratch:
        policy_path = Path(scratch) / "policy.json"
        policy_path.write_bytes(policy_bytes)
        policy = load_policy(policy_path)
    files = dict(public_export.index_files(candidate))
    document = public_export.build_document(
        policy, sorted(files.items()),
        provenance_ledger=files.get("assets/public_provenance_ledger.json"),
        manifest=files.get("assets/release_manifest.json"),
    )
    control = public_export.build_control_document(document)
    return (json.dumps(control, indent=2, ensure_ascii=False) + "\n").encode("utf-8")


def _stage_bytes(repo: Path, path: str, raw: bytes) -> None:
    """Stage exact bytes, bypassing line-ending filters, so the tree is host-independent."""
    sha = _git(repo, "hash-object", "-w", "--no-filters", "--stdin", stdin=raw).decode("ascii").strip()
    _git(repo, "update-index", "--add", "--cacheinfo", f"100644,{sha},{path}")


def _commit(repo: Path, message: str, assisted_by: str | None, *paths: str) -> str:
    if assisted_by:
        message += f"\n\nAssisted-by: {assisted_by}"
    _git(repo, "commit", "-q", "-m", message, *(("--", *paths) if paths else ()))
    return _text(repo, "rev-parse", "HEAD")


def _remove_scratch(path: Path) -> None:
    """``rmtree`` that clears the read-only bit Git sets on object files on Windows."""

    def _onexc(func, target, _exc):
        try:
            os.chmod(target, stat.S_IWRITE)
            func(target)
        except OSError:
            pass

    shutil.rmtree(path, onexc=_onexc)


def _write_record(target: Path, raw: bytes, created: list[Path], *, replace: bool = False) -> None:
    if target.exists():
        if target.read_bytes() != raw:
            if not replace:
                raise AdmitError(
                    "ADMISSION_RECORD_CONFLICT",
                    f"{target.name} already exists in the authority checkout with different bytes",
                )
            # A V4 delta is named by its profile change alone, so a new admission of the same
            # change (a different claim or binding) records its decision under the same name.
            target.write_bytes(raw)
            created.append(target)
        return
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(raw)
    created.append(target)


def _authority_inputs(private_repo: Path) -> tuple[Path, Path, dict[str, dict]]:
    """Validate the private checkout once and return its committed ledger records."""
    if not private_repo.is_dir():
        raise AdmitError(
            "AUTHORITY_MISSING",
            f"{private_repo} is not a directory; pass the authority checkout (a fork seeds its own with "
            "tools/fork_init.py, docs/FORKING.md)",
        )
    authority_root = Path(_text(private_repo, "rev-parse", "--show-toplevel"))
    if _text(authority_root, "rev-parse", "--abbrev-ref", "HEAD") != "main":
        raise AdmitError("AUTHORITY_NOT_MAIN", "the authority checkout must have main checked out")
    if _text(authority_root, "status", "--porcelain=v1", "--untracked-files=all", "--", "docs/provenance"):
        raise AdmitError("AUTHORITY_DIRTY", "docs/provenance in the authority checkout has uncommitted changes")
    authority_ledger = authority_root / TRUSTED_LEDGER
    records = provenance_ledger._detailed_records(json.loads(authority_ledger.read_text(encoding="utf-8")))
    return authority_root, authority_ledger, records


def _prepare_admission(
    *,
    pr_worktree: Path,
    paths: list[str],
    approval_basis: str | None,
    authority_root: Path,
    authority_ledger: Path,
    records: dict[str, dict],
    base: str | None,
    slug: str | None,
    date: str,
    origins: dict[str, dict] | None,
    assisted_by: str | None,
    rekey: bool,
    scratch_root: Path | None,
) -> dict:
    """Build one admission branch and return its private record bytes without committing them."""
    if rekey and approval_basis is not None:
        raise AdmitError("REKEY_BASIS_REJECTED", "--rekey reuses the recorded decision; omit --approval-basis")
    if not rekey and not (approval_basis or "").strip():
        raise AdmitError("ADMISSION_BASIS_REQUIRED", "--approval-basis must state the human decision")
    try:
        exact = [provenance_ledger._exact_path(path, code="ADMIT_PATH_NOT_EXACT") for path in paths]
    except RefreshError as error:
        raise AdmitError(error.code, str(error)) from error
    if not exact or len(exact) != len(set(exact)):
        raise AdmitError("ADMIT_PATHS_INVALID", "name each new path exactly once")
    paths = sorted(exact)
    for path in paths:
        if path in provenance_ledger.REFRESH_CONTROL_PATHS:
            raise AdmitError("ADMISSION_PATH_FORBIDDEN", f"generated/control path cannot be admitted: {path}")

    pr = Path(_text(pr_worktree, "rev-parse", "--show-toplevel"))
    head = _text(pr, "rev-parse", "HEAD")
    if base is None:
        base = _text(pr, "merge-base", "HEAD", "origin/main")
    base = _text(pr, "rev-parse", "--verify", f"{base}^{{commit}}")
    try:
        _git(pr, "merge-base", "--is-ancestor", base, head)
    except AdmitError:
        raise AdmitError(
            "TRUSTED_BASE_NOT_ANCESTOR", f"base {base[:12]} is not an ancestor of the pull request HEAD; merge it first",
        ) from None
    branch = _text(pr, "rev-parse", "--abbrev-ref", "HEAD")
    slug = slug or default_slug("" if branch == "HEAD" else branch, paths)
    if not re.fullmatch(r"\d{4}-\d{2}-\d{2}", date) or not re.fullmatch(r"[a-z0-9][a-z0-9-]*", slug):
        raise AdmitError("ADMIT_NAME_INVALID", "--slug must be lowercase words joined by '-', --date YYYY-MM-DD")

    blobs: dict[str, tuple[str, str]] = {}
    contents: dict[str, bytes] = {}
    digests: dict[str, str] = {}
    dirty = _text(pr, "status", "--porcelain=v1", "--", *paths)
    if dirty:
        raise AdmitError("ADMIT_PATH_UNCOMMITTED", f"commit the new paths before admitting them:\n{dirty}")
    # Before any byte is read or pinned: the hooks every later commit runs must have nothing
    # left to change, or the first commit after the admission would edit an admitted file.
    check_rewriting_hooks(pr, base, head, paths)
    if not rekey:
        # A test file the trusted test-file class rule admits needs no admission, and naming it
        # here would file the delta under a name the attestation does not look up for this change.
        head_blobs = verifier.read_tree(pr, verifier._rev_tree(pr, head))
        covered = [path for path in paths if provenance_ledger.rule_admits_test_file(path, head_blobs)]
        if covered:
            raise AdmitError(
                "ADMISSION_NOT_NEEDED",
                f"{', '.join(covered)}: the test-file class rule admits this test with no record, admission or "
                "policy delta; admit only the other paths",
            )
    base_policy = _git(pr, "cat-file", "blob", f"{base}:{POLICY}")
    with tempfile.TemporaryDirectory(prefix="nakagawa-admit-base-") as policy_scratch:
        policy_path = Path(policy_scratch) / "policy.json"
        policy_path.write_bytes(base_policy)
        policy = load_policy(policy_path)
    for path in paths:
        if _git(pr, "ls-tree", base, "--", path):
            raise AdmitError("ADMISSION_PATH_EXISTING", f"{path} already exists at the base; it is not a new path")
        disposition = policy.resolve(path).disposition
        if disposition != "unclassified":
            raise AdmitError(
                "ADMISSION_PATH_EXCLUDED" if disposition == "excluded" else "ADMISSION_POLICY_MISMATCH",
                f"{path} is already {disposition} by the base publication policy",
            )
        blobs[path] = _blob(pr, head, path)
        contents[path] = _git(pr, "cat-file", "blob", blobs[path][1])
        digests[path] = hashlib.sha256(contents[path]).hexdigest()
    manifest_map: dict[str, dict] = {}
    if _git(pr, "ls-tree", head, "--", RELEASE_MANIFEST):
        manifest_map, manifest_findings = publish_audit.load_release_manifest_bytes(
            _git(pr, "cat-file", "blob", f"{head}:{RELEASE_MANIFEST}"), RELEASE_MANIFEST)
        if manifest_findings:
            raise AdmitError("ADMIT_MANIFEST_UNREADABLE",
                             f"{RELEASE_MANIFEST} at the pull request HEAD: {manifest_findings[0].detail}")

    def byte_bound(path: str) -> bool:
        return bool(publish_audit.requires_byte_binding(path, contents[path], manifest_map))

    statements = classify(paths, records, origins or {}, require_origin=not rekey)
    admission_path = authority_root / ADMISSIONS / f"admission-{slug}-{date}.json"
    admit_branch = f"admit/{slug}-{date}"
    if rekey:
        admission_path = find_admission(authority_root, statements, digests)
        recorded = json.loads(admission_path.read_text(encoding="utf-8"))
        approval_basis = recorded["approval_basis"]
        statements = [
            {key: value for key, value in statement.items() if key != "sha256"}
            for statement in recorded["reviewed_new_paths"]
        ]
        admit_branch = f"admit/{slug}-{date}-{base[:8]}"
    if not rekey:
        for statement in statements:
            # Recorded only where it departs from the default for the origin, so an admission
            # that takes the default keeps the record shape admissions had before V4.
            origin = (origins or {}).get(statement["path"], {})
            if "binding" not in origin and byte_bound(statement["path"]):
                origin = {**origin, "binding": "bytes"}
            chosen = statement_binding({**statement, **origin})
            if chosen != statement_binding(statement):
                statement["binding"] = chosen
    for statement in statements:
        if statement_binding(statement) == "claim" and byte_bound(statement["path"]):
            raise AdmitError(
                "ADMISSION_BINDING_BYTES_REQUIRED",
                f"{statement['path']} is binary, under assets/vfpu/ or waived by the release manifest, so its "
                "admission must bind its bytes; "
                + ("a re-key reuses the recorded claim binding, so admit the path again without --rekey"
                   if rekey else "omit the claim binding or pass --binding bytes"),
            )
    if approval_basis is None:
        raise AdmitError("ADMISSION_BASIS_REQUIRED", "approval_basis must state the human decision")
    candidate_policy, delta_record, authority_bytes, admission_bytes = build_records(
        base_policy=base_policy, paths=paths, digests=digests,
        statements=statements, approval_basis=approval_basis, records=records,
    )
    if rekey:
        admission_bytes = admission_path.read_bytes()
    candidate_sha = hashlib.sha256(candidate_policy).hexdigest()
    admission_rel = admission_path.relative_to(authority_root).as_posix()
    # One V4 delta, valid on any base where this change is still exactly the approved one
    # (#1673) and for any later bytes of a claim-bound path. No nested V1/V2 record: it binds
    # no claim, so the attestation refuses one for an added path anyway.
    record_bytes = {
        admission_rel: admission_bytes,
        delta_record: authority_bytes,
    }
    if _git(pr, "branch", "--list", admit_branch):
        raise AdmitError("ADMIT_BRANCH_EXISTS", f"local branch {admit_branch} already exists")

    scratch = Path(tempfile.mkdtemp(prefix="nakagawa-admit-", dir=scratch_root))
    try:
        candidate = scratch / "candidate"
        _git(scratch, "clone", "-q", "--shared", "--no-checkout", str(pr), str(candidate))
        _git(candidate, "checkout", "-q", "--detach", base)
        for path, (mode, sha) in blobs.items():
            _git(candidate, "update-index", "--add", "--cacheinfo", f"{mode},{sha},{path}")
        _stage_bytes(candidate, POLICY, candidate_policy)
        _stage_bytes(candidate, EXPORT, _control_export(candidate, candidate_policy))
        _git(candidate, "checkout-index", "-f", "--", *paths, POLICY, EXPORT)
        candidate_commit = _commit(candidate, f"candidate: admit {slug}", assisted_by)

        # The generation checks each statement's digest against the candidate, which carries the
        # current bytes. A re-key of a claim-bound path may differ from the digest recorded at
        # admission; find_admission already held every byte-bound path to its recorded digest.
        generation = json.loads(admission_bytes.decode("utf-8"))
        generation["reviewed_new_paths"] = [
            {**statement, "sha256": digests[statement["path"]]} for statement in generation["reviewed_new_paths"]
        ]
        admission_authority = scratch / "admission-authority.json"
        admission_authority.write_bytes(_canonical(generation))
        base_policy_path = scratch / "base-policy.json"
        base_policy_path.write_bytes(base_policy)
        try:
            provenance_ledger.admit_new_reviewed(
                trusted_ledger=authority_ledger,
                admission_authority=admission_authority,
                candidate_tree=str(candidate),
                trusted_tree=base,
                paths=paths,
                trusted_policy=base_policy_path,
            )
        except RefreshError as error:
            raise AdmitError(error.code, str(error)) from error
        # admit-new-reviewed writes the hashed trusted generation; the branch a pull request
        # merges carries the committed claims form (#1673), so the merge adds only the new
        # entries instead of rewriting every line of the ledger.
        ledger_file = candidate / "assets" / "public_provenance_ledger.json"
        ledger_file.write_bytes(provenance_ledger.claims_ledger_bytes(
            json.loads(ledger_file.read_text(encoding="utf-8"))))
        _git(candidate, "add", "-A")
        admission_commit = _commit(candidate, f"provenance: admit {slug}", assisted_by)
        ledger = _git(candidate, "cat-file", "blob", f"{admission_commit}:assets/public_provenance_ledger.json")
        candidate_tree = _text(candidate, "rev-parse", f"{candidate_commit}^{{tree}}")
        _git(pr, "fetch", "-q", str(candidate), f"{admission_commit}:refs/heads/{admit_branch}")
    finally:
        _remove_scratch(scratch)
    return {
        "paths": paths,
        "statements": statements,
        "base": base,
        "candidate_commit": candidate_commit,
        "candidate_tree": candidate_tree,
        "admission_commit": admission_commit,
        "admit_branch": admit_branch,
        "candidate_policy_sha256": candidate_sha,
        "policy_delta_record": delta_record,
        "records": sorted(record_bytes),
        "record_bytes": record_bytes,
        "replaceable": frozenset() if rekey else frozenset({delta_record}),
        "private_commit": None,
        "pushed": False,
        "ledger": ledger,
        "pr_worktree": pr,
        "authority_root": authority_root,
        "slug": slug,
        "date": date,
        "rekey": rekey,
    }


def _write_authority_commit(
    *, authority_root: Path, records: dict[str, bytes], message: str, assisted_by: str | None, push: bool,
    replaceable: frozenset[str] = frozenset(),
) -> tuple[list[str], str, bool]:
    """Write a set of authority files and commit them together, optionally pushing private main.

    ``replaceable`` names the records a new decision may overwrite (a fresh admission's V4
    delta); any other existing record with different bytes is a conflict.
    """
    created: list[Path] = []
    originals = {
        relative: (authority_root / relative).read_bytes()
        for relative in records if (authority_root / relative).is_file()
    }
    private_commit = _text(authority_root, "rev-parse", "HEAD")
    try:
        for relative, raw in sorted(records.items()):
            _write_record(authority_root / relative, raw, created, replace=relative in replaceable)
        if created:
            paths = sorted(target.relative_to(authority_root).as_posix() for target in created)
            _git(authority_root, "add", "--", *paths)
            private_commit = _commit(authority_root, message, assisted_by, *paths)
    except BaseException:
        # Nothing was committed (a refused commit-msg hook, signing or identity): unstage and
        # restore every record, so the next run does not stop at AUTHORITY_DIRTY.
        if created:
            try:
                _git(authority_root, "reset", "-q", "--",
                     *(target.relative_to(authority_root).as_posix() for target in created))
            except AdmitError:
                pass
        for target in created:
            relative = target.relative_to(authority_root).as_posix()
            if relative in originals:
                target.write_bytes(originals[relative])
            else:
                target.unlink(missing_ok=True)
        raise
    pushed = False
    if push:
        _git(authority_root, "push", "-q", "origin", "HEAD:main")
        pushed = True
    return sorted(records), private_commit, pushed


def _remove_created_branches(plans: list[dict]) -> None:
    """Remove only admission refs created by this in-memory batch after a failure."""
    seen: set[tuple[str, str]] = set()
    for plan in plans:
        key = (str(plan["pr_worktree"]), plan["admit_branch"])
        if key in seen:
            continue
        seen.add(key)
        try:
            _git(Path(key[0]), "update-ref", "-d", f"refs/heads/{key[1]}")
        except AdmitError:
            pass


def admit(
    *,
    pr_worktree: Path,
    paths: list[str],
    approval_basis: str | None,
    private_repo: Path,
    base: str | None = None,
    slug: str | None = None,
    date: str | None = None,
    origins: dict[str, dict] | None = None,
    assisted_by: str | None = None,
    push: bool = False,
    rekey: bool = False,
    scratch_root: Path | None = None,
) -> AdmissionResult:
    """Admit ``paths`` and write their V4 policy delta."""
    authority_root, authority_ledger, records = _authority_inputs(private_repo)
    resolved_date = date or datetime.date.today().isoformat()
    plan = _prepare_admission(
        pr_worktree=pr_worktree, paths=paths, approval_basis=approval_basis,
        authority_root=authority_root, authority_ledger=authority_ledger, records=records,
        base=base, slug=slug, date=resolved_date, origins=origins, assisted_by=assisted_by,
        rekey=rekey, scratch_root=scratch_root,
    )
    commit_kind = "re-key" if rekey else "admit"
    bytes_bound = sum(1 for statement in plan["statements"] if statement_binding(statement) == "bytes")
    try:
        record_paths, private_commit, pushed = _write_authority_commit(
            authority_root=authority_root,
            records=plan["record_bytes"],
            message=(
                f"provenance: {commit_kind} {plan['slug']} ({resolved_date})\n\n"
                f"V4 policy delta {Path(plan['policy_delta_record']).stem[:8]}; the delta binds "
                f"{len(plan['paths'])} new path(s) to their origin claims, {bytes_bound} of them also to "
                "their exact SHA-256 as byte-identical imports."
            ),
            assisted_by=assisted_by, push=False, replaceable=plan["replaceable"],
        )
    except AdmitError:
        # Nothing was recorded, so the admission branch this run created describes no decision.
        _remove_created_branches([plan])
        raise
    if push:
        # The private commit holds the decision now: a failed push keeps the admission branch
        # and says what is left, as admit_batch does.
        try:
            _git(authority_root, "push", "-q", "origin", "HEAD:main")
        except AdmitError as error:
            raise AdmitError(
                "PRIVATE_PUSH_FAILED",
                f"the private records are committed at {private_commit[:12]} and the admission branch "
                f"{plan['admit_branch']} is kept, but the push failed ({error}); push with "
                f'`git -C "{authority_root}" push origin main`, then continue with the remaining steps',
            ) from None
        pushed = True
    plan.update(records=record_paths, private_commit=private_commit, pushed=pushed)
    return cast(AdmissionResult, plan)  # Preparation defines the other keys; the commit fills these three.


def _batch_entries(document: object, *, resume: bool = False) -> list[dict]:
    """Validate JSON entries and cross-entry path uniqueness before repository mutation."""
    if not isinstance(document, list):
        raise AdmitError("BATCH_FILE_INVALID", "--batch JSON must be a list of entries")
    if len(document) < 2:
        raise AdmitError("BATCH_SIZE_INVALID", "batch operations need at least 2 entries")
    normalized = []
    slugs: set[str] = set()
    all_paths: set[str] = set()
    for index, entry in enumerate(document):
        required = {"pr_worktree", "paths", "slug"}
        if not resume:
            required.add("approval_basis")
        allowed = required | {"approval_basis", "origins"}
        if not isinstance(entry, dict) or not required.issubset(entry) or set(entry) - allowed:
            expected_fields = "pr_worktree, paths, slug, and optional approval_basis/origins" if resume else (
                "pr_worktree, paths, slug, approval_basis, and optional origins"
            )
            raise AdmitError(
                "BATCH_ENTRY_INVALID",
                f"entry {index + 1} must have {expected_fields}",
            )
        if not isinstance(entry["pr_worktree"], str) or not entry["pr_worktree"]:
            raise AdmitError("BATCH_ENTRY_INVALID", f"entry {index + 1} pr_worktree must be a non-empty path")
        if not isinstance(entry["paths"], list) or not entry["paths"] or not all(
            isinstance(path, str) for path in entry["paths"]
        ):
            raise AdmitError("BATCH_ENTRY_INVALID", f"entry {index + 1} paths must be a non-empty string list")
        slug = entry["slug"]
        if not isinstance(slug, str) or not re.fullmatch(r"[a-z0-9][a-z0-9-]*", slug):
            raise AdmitError("ADMIT_NAME_INVALID", f"entry {index + 1} slug must be lowercase words joined by '-'")
        if slug in slugs:
            raise AdmitError("BATCH_SLUG_DUPLICATE", f"batch entries must use distinct slugs: {slug}")
        slugs.add(slug)
        approval_basis = entry.get("approval_basis")
        if approval_basis is not None and (not isinstance(approval_basis, str) or not approval_basis.strip()):
            raise AdmitError("BATCH_ENTRY_INVALID", f"entry {index + 1} approval_basis must be a non-empty string")
        if not resume and approval_basis is None:
            raise AdmitError("ADMISSION_BASIS_REQUIRED", f"entry {index + 1} approval_basis must state the human decision")
        origins = entry.get("origins", {})
        if not isinstance(origins, dict):
            raise AdmitError("BATCH_ENTRY_INVALID", f"entry {index + 1} origins must map paths to origin fields")
        try:
            exact = [provenance_ledger._exact_path(path, code="ADMIT_PATH_NOT_EXACT") for path in entry["paths"]]
        except RefreshError as error:
            raise AdmitError(error.code, str(error)) from error
        if len(exact) != len(set(exact)):
            raise AdmitError("ADMIT_PATHS_INVALID", f"entry {index + 1} must name each new path exactly once")
        overlap = all_paths.intersection(exact)
        if overlap:
            raise AdmitError("BATCH_PATH_OVERLAP", f"batch entries name the same path: {', '.join(sorted(overlap))}")
        all_paths.update(exact)
        normalized.append({
            "pr_worktree": Path(entry["pr_worktree"]),
            "paths": exact,
            "slug": slug,
            "approval_basis": approval_basis,
            "origins": origins,
        })
    return normalized


def admit_batch(
    *, batch: object, private_repo: Path, base: str | None = None, date: str | None = None,
    assisted_by: str | None = None, push: bool = False, scratch_root: Path | None = None,
    resume: bool = False,
) -> dict:
    """Admit independent pull requests together, one admission and one V4 delta each.

    Each V4 delta records only its own pull request's paths, so the entries may land in
    any order with no re-key. ``resume`` re-issues the deltas from the recorded admissions
    (for entries admitted before V4 deltas existed).
    """
    entries = _batch_entries(batch, resume=resume)
    authority_root, authority_ledger, ledger_records = _authority_inputs(private_repo)
    resolved_date = date or datetime.date.today().isoformat()
    first_pr = Path(_text(entries[0]["pr_worktree"], "rev-parse", "--show-toplevel"))
    shared_base = base or _text(first_pr, "merge-base", "HEAD", "origin/main")
    shared_base = _text(first_pr, "rev-parse", "--verify", f"{shared_base}^{{commit}}")

    plans: list[dict] = []
    private_committed = False
    try:
        for entry in entries:
            plans.append(_prepare_admission(
                pr_worktree=entry["pr_worktree"], paths=entry["paths"],
                approval_basis=None if resume else entry["approval_basis"],
                authority_root=authority_root, authority_ledger=authority_ledger, records=ledger_records,
                base=shared_base, slug=entry["slug"], date=resolved_date, origins=entry["origins"],
                assisted_by=assisted_by, rekey=resume, scratch_root=scratch_root,
            ))

        all_record_bytes: dict[str, bytes] = {}
        replaceable = frozenset().union(*(plan["replaceable"] for plan in plans))
        for plan in plans:
            for path, raw in plan["record_bytes"].items():
                if path in all_record_bytes and all_record_bytes[path] != raw:
                    raise AdmitError("BATCH_RECORD_CONFLICT", f"batch records disagree at {path}")
                all_record_bytes[path] = raw
        deltas = [
            {"entry_slug": plan["slug"], "paths": plan["paths"], "record": plan["policy_delta_record"]}
            for plan in plans
        ]
        verb = "re-issue V4 deltas for" if resume else "batch admit"
        message = (
            f"provenance: {verb} {len(plans)} pull requests ({resolved_date})\n\n"
            f"One V4 policy delta per pull request, valid in any landing order."
        )

        _record_paths, private_commit, pushed = _write_authority_commit(
            authority_root=authority_root,
            records=all_record_bytes,
            message=message,
            assisted_by=assisted_by, push=False, replaceable=replaceable,
        )
        private_committed = True
        if push:
            _git(authority_root, "push", "-q", "origin", "HEAD:main")
            pushed = True
    except BaseException:
        if not private_committed:
            _remove_created_branches(plans)
        raise

    for plan in plans:
        plan.update(private_commit=private_commit, pushed=pushed)
        plan.pop("record_bytes", None)
        plan.pop("replaceable", None)
    return {
        "base": shared_base,
        "entries": plans,
        "private_commit": private_commit,
        "pushed": pushed,
        "records": sorted(all_record_bytes),
        "delta_count": len(deltas),
        "deltas": deltas,
    }


def issue_policy_delta(
    *,
    pr_worktree: Path,
    private_repo: Path,
    approval_basis: str | None,
    base: str | None = None,
    assisted_by: str | None = None,
    push: bool = False,
) -> dict:
    """Write the V4 policy delta for a pull request whose profile change adds no path.

    This covers removed paths, exclude-list changes and rule changes. The change is
    read from the profile at ``base`` (default: the merge-base of HEAD and
    origin/main) to the committed profile at HEAD. The V4 delta stays valid on a
    later base as long as each removed or excluded path's precondition and each
    changed rule field's earlier value still hold there. A delta that adds a path
    needs an admission with trusted records instead, so it is refused here.
    """
    if not approval_basis or not approval_basis.strip():
        raise AdmitError("APPROVAL_BASIS_REQUIRED", "--policy-delta records the human decision; pass --approval-basis")
    authority_root, _ledger, _records = _authority_inputs(private_repo)
    repo = Path(_text(pr_worktree, "rev-parse", "--show-toplevel"))
    head = _text(repo, "rev-parse", "--verify", "HEAD")
    resolved_base = _text(repo, "rev-parse", "--verify", f"{base}^{{commit}}") if base else \
        _text(repo, "merge-base", "HEAD", "origin/main")
    # A base the branch does not contain would read paths main admitted since as removed by it.
    try:
        _git(repo, "merge-base", "--is-ancestor", resolved_base, head)
    except AdmitError:
        raise AdmitError("TRUSTED_BASE_NOT_ANCESTOR", f"base {resolved_base[:12]} is not an ancestor of HEAD") from None
    baseline_policy = _git(repo, "cat-file", "blob", f"{resolved_base}:{POLICY}")
    candidate_policy = _git(repo, "cat-file", "blob", f"{head}:{POLICY}")
    try:
        canonical = _canonical_profile_bytes(json.loads(candidate_policy.decode("utf-8")))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise AdmitError("POLICY_PROFILE_INVALID", f"cannot read the HEAD profile: {error}") from error
    if canonical != candidate_policy:
        raise AdmitError("POLICY_PROFILE_NOT_CANONICAL",
                         f"{POLICY} at HEAD is not in canonical form; rewrite it with sorted path lists first")
    delta = provenance_ledger._classify_policy_delta(
        json.loads(baseline_policy.decode("utf-8")), json.loads(candidate_policy.decode("utf-8")))
    if not any(delta.values()):
        raise AdmitError("POLICY_DELTA_EMPTY", f"{POLICY} at HEAD equals the base profile; no delta is needed")
    if delta["include_added"]:
        raise AdmitError("POLICY_DELTA_ADDS_PATHS",
                         "the delta adds public paths; admit them (with their trusted records) instead: "
                         + ", ".join(delta["include_added"]))
    record, authority, delta = policy_delta_authority(baseline_policy, candidate_policy)
    candidate_sha = hashlib.sha256(candidate_policy).hexdigest()
    baseline_sha = hashlib.sha256(baseline_policy).hexdigest()
    summary = "; ".join(
        f"{key} {', '.join(values)}" for key, values in delta.items() if values)
    record_paths, private_commit, pushed = _write_authority_commit(
        authority_root=authority_root,
        records={record: authority},
        message=(
            f"provenance: V4 policy delta {Path(record).stem[:8]} (from profile {baseline_sha[:8]} "
            f"to {candidate_sha[:8]})\n\n"
            f"{summary}.\n\nApproval basis: {approval_basis.strip()}"
        ),
        assisted_by=assisted_by, push=push,
    )
    return {
        "base": resolved_base,
        "head": head,
        "delta": delta,
        "schema_version": json.loads(authority)["schema_version"],
        "baseline_policy_sha256": baseline_sha,
        "candidate_policy_sha256": candidate_sha,
        "records": record_paths,
        "private_commit": private_commit,
        "pushed": pushed,
        "authority_root": authority_root,
    }


#: The path lists of a V4 authority, in the order its document carries them.
_V4_PATH_LISTS = ("include_added", "include_removed", "exclude_added", "exclude_removed")


def _v4_selector_of(document: dict) -> dict:
    """The selector a stored V4 document is named after: its added entries reduced to their paths."""
    return {**document, "include_added": [item["path"] for item in document["include_added"]]}


def _load_v4_component(authority_root: Path, key: str) -> dict:
    """Read one committed V4 delta strictly and check that it is filed under its own selector."""
    if not re.fullmatch(r"[0-9a-f]{64}", key):
        raise AdmitError("COMPOSE_V4_COMPONENTS_INVALID", f"component {key!r} is not a 64-hex V4 delta name")
    path = authority_root / POLICY_DELTAS_V4 / f"{key}.json"
    if not path.is_file():
        raise AdmitError("COMPOSE_V4_COMPONENT_MISSING", f"no V4 delta {key} in the authority checkout")
    raw = path.read_bytes()
    try:
        document: dict = provenance_ledger._read_policy_delta_v4_document(raw)
    except RefreshError as error:
        raise AdmitError("COMPOSE_V4_COMPONENT_INVALID", f"V4 delta {key[:12]}: {error}") from error
    if raw != provenance_ledger.policy_delta_v3_bytes(document):
        raise AdmitError("COMPOSE_V4_COMPONENT_INVALID", f"V4 delta {key[:12]} is not in canonical form")
    if hashlib.sha256(provenance_ledger.policy_delta_v3_bytes(_v4_selector_of(document))).hexdigest() != key:
        raise AdmitError("COMPOSE_V4_COMPONENT_KEY_MISMATCH", f"V4 delta {key[:12]} is not named after its selector")
    return document


def compose_policy_delta_v4(
    *,
    worktree: Path,
    base: str,
    components: list[str],
    private_repo: Path,
    assisted_by: str | None = None,
    push: bool = False,
) -> dict:
    """Write the V4 delta of a landing batch that carries several admitted profile changes.

    The attestation looks up one V4 delta, named after the batch's whole profile change from
    ``base`` to the worktree's ``HEAD``. Each pull request in the batch already has its own
    admitted V4 delta (``components``); this writes their union under the batch's name. It
    makes no new decision, like ``--rekey``: it refuses unless the components are disjoint
    (no added, removed or excluded path in two of them, rule changes in at most one), cover
    the batch's profile change exactly, and still carry each added path's current trusted
    claim, and unless their union equals ``derive_policy_delta_v4`` of the two profiles byte
    for byte. The private commit records the component names.
    """
    keys = list(components)
    if len(keys) < 2 or len(keys) != len(set(keys)):
        raise AdmitError("COMPOSE_V4_COMPONENTS_INVALID", "name two or more distinct component V4 deltas")
    authority_root, _ledger, records = _authority_inputs(private_repo)
    repo = Path(_text(worktree, "rev-parse", "--show-toplevel"))
    head = _text(repo, "rev-parse", "--verify", "HEAD^{commit}")
    resolved_base = _text(repo, "rev-parse", "--verify", f"{base}^{{commit}}")
    try:
        _git(repo, "merge-base", "--is-ancestor", resolved_base, head)
    except AdmitError:
        raise AdmitError("TRUSTED_BASE_NOT_ANCESTOR", f"base {resolved_base[:12]} is not an ancestor of HEAD") from None
    baseline_policy = _git(repo, "cat-file", "blob", f"{resolved_base}:{POLICY}")
    candidate_policy = _git(repo, "cat-file", "blob", f"{head}:{POLICY}")
    try:
        baseline_document = json.loads(baseline_policy.decode("utf-8"))
        candidate_document = json.loads(candidate_policy.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise AdmitError("POLICY_PROFILE_INVALID", f"cannot read the profiles: {error}") from error
    if _canonical_profile_bytes(candidate_document) != candidate_policy:
        raise AdmitError("POLICY_PROFILE_NOT_CANONICAL", f"{POLICY} at HEAD is not in canonical form")

    documents = {key: _load_v4_component(authority_root, key) for key in keys}
    # The attestation takes the test files the trusted test-file class rule admits out of the
    # batch's change first, so the composed delta records what is left, under that name. A
    # component admitted before the rule may name such a file; then the whole change is composed.
    # A profile that does not load takes out nothing: the checks below name what is wrong with it.
    rule_paths: set[str] = set()
    with tempfile.TemporaryDirectory(prefix="nakagawa-compose-") as scratch:
        try:
            trusted_loaded = verifier._load_policy_bytes(
                baseline_policy, Path(scratch), "base.json", code="TRUSTED_POLICY_INVALID")
            candidate_loaded = verifier._load_policy_bytes(
                candidate_policy, Path(scratch), "candidate.json", code="CANDIDATE_POLICY_INVALID")
        except verifier.VerifyError:
            split = None
        else:
            split = verifier.rule_test_split(
                base_policy_bytes=baseline_policy, candidate_policy_bytes=candidate_policy,
                base_blobs=verifier.read_tree(repo, verifier._rev_tree(repo, resolved_base)),
                candidate_blobs=verifier.read_tree(repo, verifier._rev_tree(repo, head)),
                trusted_policy=trusted_loaded, candidate_policy=candidate_loaded,
            )
            rule_paths = set(split.added) | set(split.removed)
    named = {path for document in documents.values() for field in _V4_PATH_LISTS
             for path in _v4_selector_of(document)[field]}
    if split is not None and rule_paths and not rule_paths & named:
        if split.residual_policy_bytes is None:
            raise AdmitError(
                "COMPOSE_V4_NOT_NEEDED",
                "the batch's profile change is only test files the test-file class rule admits; it needs no delta",
            )
        candidate_document = json.loads(split.residual_policy_bytes.decode("utf-8"))
    owner: dict[str, tuple[str, str]] = {}
    with_rules = []
    for key, document in documents.items():
        for field in _V4_PATH_LISTS:
            names = _v4_selector_of(document)[field]
            for path in names:
                # Within one component a path may sit in two lists as a move; across components never.
                if path in owner and owner[path][0] != key:
                    other_key, other_field = owner[path]
                    both_exclude = field.startswith("exclude_") and other_field.startswith("exclude_")
                    raise AdmitError(
                        "COMPOSE_V4_EXCLUDE_OVERLAP" if both_exclude else "COMPOSE_V4_PATH_OVERLAP",
                        f"{path} is in {other_field} of {other_key[:12]} and {field} of {key[:12]}; "
                        "overlapping changes need one admission of the combined change",
                    )
                owner.setdefault(path, (key, field))
        if document["rule_changes"]:
            with_rules.append(key)
    if len(with_rules) > 1:
        raise AdmitError(
            "COMPOSE_V4_RULE_CHANGES_SHARED",
            f"rule changes in more than one component ({', '.join(key[:12] for key in with_rules)}); "
            "land them in separate batches",
        )

    actual = provenance_ledger._classify_policy_delta(baseline_document, candidate_document)
    for field in (*_V4_PATH_LISTS, "rule_changes"):
        approved: set[str] = set()
        for document in documents.values():
            approved |= {item["key"] for item in document["rule_changes"]} if field == "rule_changes" \
                else set(_v4_selector_of(document)[field])
        uncovered = sorted(set(actual[field]) - approved)
        if uncovered:
            raise AdmitError("COMPOSE_V4_PATH_UNCOVERED",
                             f"the batch's {field} {', '.join(uncovered)} is in no component; admit it first")
        absent = sorted(approved - set(actual[field]))
        if absent:
            raise AdmitError("COMPOSE_V4_COMPONENT_NOT_IN_CANDIDATE",
                             f"a component's {field} {', '.join(absent)} is not in the batch's profile change")

    entries = {item["path"]: item for document in documents.values() for item in document["include_added"]}
    digests: dict[str, str] = {}
    for path, item in sorted(entries.items()):
        try:
            current = provenance_ledger.admission_claim(path, records.get(path))
        except RefreshError as error:
            raise AdmitError("COMPOSE_V4_CLAIM_MISMATCH", f"{path}: {error}") from error
        if current != item["claim"]:
            raise AdmitError(
                "COMPOSE_V4_CLAIM_MISMATCH",
                f"{path}: its component records claim {item['claim']}, the trusted ledger now gives {current}; "
                "a changed claim needs a new admission",
            )
        try:
            digests[path] = hashlib.sha256(_git(repo, "cat-file", "blob", f"{head}:{path}")).hexdigest()
        except AdmitError:
            raise AdmitError("POLICY_DELTA_ADDED_PATH_MISSING", f"HEAD does not carry {path}") from None
        if item["binding"] == "bytes" and item["sha256"] != digests[path]:
            raise AdmitError(
                "COMPOSE_V4_BYTES_MISMATCH",
                f"{path} is bound to sha256 {item['sha256']} and HEAD carries {digests[path]}",
            )

    union = {
        "kind": provenance_ledger.POLICY_DELTA_KIND,
        "schema_version": provenance_ledger.POLICY_DELTA_V4_SCHEMA_VERSION,
        "include_added": [entries[path] for path in sorted(entries)],
        **{field: sorted(path for document in documents.values() for path in document[field])
           for field in _V4_PATH_LISTS[1:]},
        "rule_changes": sorted((item for document in documents.values() for item in document["rule_changes"]),
                               key=lambda item: item["key"]),
    }
    try:
        derived = provenance_ledger.derive_policy_delta_v4(
            baseline_document, candidate_document,
            digest_of=digests.get,
            claim_of=lambda path: provenance_ledger.admission_claim(path, records.get(path)),
            binding_of=lambda path: entries[path]["binding"],
        )
        key = provenance_ledger.policy_delta_v4_key(baseline_document, candidate_document)
    except RefreshError as error:
        raise AdmitError(error.code, str(error)) from error
    authority = provenance_ledger.policy_delta_v3_bytes(derived)
    if provenance_ledger.policy_delta_v3_bytes(union) != authority:
        raise AdmitError(
            "COMPOSE_V4_UNION_MISMATCH",
            "the components' union differs from the delta derived from the two profiles (a rule changed on the "
            "base since its admission?)",
        )
    record = f"{POLICY_DELTAS_V4}/{key}.json"
    record_paths, private_commit, pushed = _write_authority_commit(
        authority_root=authority_root,
        records={record: authority},
        message=(
            f"provenance: compose V4 policy delta {key[:8]} from {len(keys)} admitted deltas\n\n"
            "The union of these admitted V4 deltas, for one landing batch; no new decision:\n"
            + "".join(f"- {component}\n" for component in keys)
            + f"\nBase {resolved_base}, candidate profile {hashlib.sha256(candidate_policy).hexdigest()}."
        ),
        assisted_by=assisted_by, push=push,
    )
    return {
        "base": resolved_base,
        "head": head,
        "key": key,
        "components": keys,
        "records": record_paths,
        "private_commit": private_commit,
        "pushed": pushed,
        "authority_root": authority_root,
        "delta": provenance_ledger._normalized_derived_delta(derived),
    }


def _unmerged_sides(repo: Path, path: str, code: str) -> list[tuple[str, Callable[[], bytes]]] | None:
    """The merge base, ours and theirs Git left in the index for an unmerged ``path``, or ``None``.

    Each side is (label, reader of its bytes), from index stages 1, 2 and 3, which a merge, a
    squash merge, a cherry-pick and a rebase all leave for a conflicted file."""
    listed = _git(repo, "ls-files", "--unmerged", "-z", "--", path).decode("utf-8")
    stages: dict[str, str] = {}
    for record in filter(None, listed.split("\0")):
        meta, _, name = record.partition("\t")
        fields = meta.split()
        if name != path or len(fields) != 3 or fields[2] in stages:
            raise AdmitError(code, f"unexpected unmerged index entry for {path}")
        stages[fields[2]] = fields[1]
    if not stages:
        return None
    if set(stages) != {"1", "2", "3"}:
        raise AdmitError(
            code, f"{path} must be unmerged with a merge base, ours and theirs (index stages 1, 2 and 3)",
        )
    return [
        (f"index stage {stage} ({name})", functools.partial(_git, repo, "cat-file", "blob", stages[stage]))
        for stage, name in (("1", "merge base"), ("2", "ours"), ("3", "theirs"))
    ]


def _merge_head_sides(repo: Path) -> list[tuple[str, Callable[[], bytes]]] | None:
    """The profile's merge base, ours and theirs from ``HEAD`` and ``MERGE_HEAD``, or ``None`` with no merge."""
    try:
        head = _text(repo, "rev-parse", "--verify", "HEAD")
        merge_head = _text(repo, "rev-parse", "--verify", "MERGE_HEAD")
    except AdmitError:
        return None
    try:
        merge_base = _text(repo, "merge-base", head, merge_head)
    except AdmitError as error:
        raise AdmitError("MERGE_PROFILE_INPUT_INVALID", "the merge sides have no merge base") from error
    return [
        (revision[:12], functools.partial(_git, repo, "show", f"{revision}:{POLICY}"))
        for revision in (merge_base, head, merge_head)
    ]


def _strict_side_json(raw: bytes, *, code: str, label: str) -> object:
    """Parse one merge side as the verifier reads a control: UTF-8, JSON, no repeated key."""
    def reject_duplicates(pairs: list[tuple[str, object]]) -> dict:
        result: dict = {}
        for key, value in pairs:
            if key in result:
                raise AdmitError(code, f"{label} repeats the key {key!r}")
            result[key] = value
        return result

    try:
        returned: object = json.loads(raw.decode("utf-8"), object_pairs_hook=reject_duplicates)
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise AdmitError(code, f"cannot read {label}") from error
    return returned


def _read_sides(sides: list[tuple[str, Callable[[], bytes]]], *, path: str, code: str) -> list[dict]:
    documents = []
    for label, read in sides:
        try:
            raw = read()
        except AdmitError as error:
            raise AdmitError(code, f"cannot read {path} from merge side {label}") from error
        document = _strict_side_json(raw, code=code, label=f"{path} from merge side {label}")
        if not isinstance(document, dict):
            raise AdmitError(code, f"{path} must be a JSON object on every merge side")
        documents.append(document)
    return documents


def _merged_profile(sides: list[tuple[str, Callable[[], bytes]]]) -> bytes:
    """The three-way merge of the profile's include and exclude path lists."""
    side_documents = _read_sides(sides, path=POLICY, code="MERGE_PROFILE_INPUT_INVALID")
    for document in side_documents:
        for field in ("include_paths", "exclude_paths"):
            if not isinstance(document.get(field), list) or not all(
                isinstance(path, str) for path in document[field]
            ):
                raise AdmitError("MERGE_PROFILE_INPUT_INVALID", f"{POLICY} {field} must be a list of strings")
    base, ours, theirs = side_documents
    path_fields = {"include_paths", "exclude_paths"}
    ours_other = {key: value for key, value in ours.items() if key not in path_fields}
    theirs_other = {key: value for key, value in theirs.items() if key not in path_fields}
    if ours_other != theirs_other:
        raise AdmitError(
            "MERGE_PROFILE_NON_PATH_FIELD_CHANGED",
            "merge sides changed a profile field other than include_paths or exclude_paths",
        )
    merged = dict(ours)
    for field in path_fields:
        before, mine, other = set(base[field]), set(ours[field]), set(theirs[field])
        merged[field] = sorted((before | mine | other) - (before - mine) - (before - other))
    both = sorted(set(merged["include_paths"]) & set(merged["exclude_paths"]))
    if both:
        raise AdmitError(
            "MERGE_PROFILE_PATH_CONFLICT",
            f"the merge would include and exclude the same path: {', '.join(both)}",
        )
    return _canonical_profile_bytes(merged)


def _merged_ledger(sides: list[tuple[str, Callable[[], bytes]]]) -> bytes:
    """The three-way merge of the claims ledger's entries, one path at a time.

    An entry keeps the merge base's form unless one side changed it (added, edited or dropped
    it); both sides changing the same entry differently refuses. Every other field must agree
    on both sides. Each side is read in its claims form (:func:`provenance_ledger.claims_ledger`),
    and the result is that form, which every refresh writes, in path order."""
    # A side may still be in the hashed form an older branch committed; its claims are the same.
    documents = [
        provenance_ledger.claims_ledger(document)
        for document in _read_sides(sides, path=LEDGER, code="MERGE_LEDGER_INPUT_INVALID")
    ]
    for (label, _read), document in zip(sides, documents, strict=True):
        if provenance_ledger.validate_ledger(document):
            raise AdmitError(
                "MERGE_LEDGER_INPUT_INVALID", f"{LEDGER} on merge side {label} is not a valid claims ledger",
            )
    base, ours, theirs = documents
    if {key: value for key, value in ours.items() if key != "entries"} != {
        key: value for key, value in theirs.items() if key != "entries"
    }:
        raise AdmitError(
            "MERGE_LEDGER_NON_ENTRY_FIELD_CHANGED", "merge sides changed a ledger field other than its entries",
        )
    by_path = [{entry["path"]: entry for entry in document["entries"]} for document in documents]
    entries, conflicts = [], []
    for path in sorted(set(by_path[0]) | set(by_path[1]) | set(by_path[2])):
        before, mine, other = (side.get(path) for side in by_path)
        if mine == other or other == before:
            chosen = mine
        elif mine == before:
            chosen = other
        else:
            conflicts.append(path)
            continue
        if chosen is not None:
            entries.append(chosen)
    if conflicts:
        raise AdmitError(
            "MERGE_LEDGER_ENTRY_CONFLICT",
            "both merge sides changed the ledger entry differently for: " + ", ".join(conflicts),
        )
    merged = dict(ours)
    merged["entries"] = entries
    errors = provenance_ledger.validate_ledger(merged)
    if errors:
        raise AdmitError("MERGE_LEDGER_INPUT_INVALID", "the merged ledger is not valid: " + "; ".join(errors))
    returned: bytes = provenance_ledger.claims_ledger_bytes(merged)
    return returned


def _control_target(repo: Path, path: str) -> Path:
    """Where ``merge_profile`` writes ``path``; refuses a symlinked component."""
    current = repo
    for part in PurePosixPath(path).parts:
        current /= part
        if current.is_symlink():
            raise AdmitError("MERGE_PROFILE_UNSAFE_PATH", f"refusing symlinked control path component: {current}")
    return repo.joinpath(*PurePosixPath(path).parts)


def merge_profile(worktree: Path) -> dict:
    """Resolve a conflict on the generated controls: write and stage the profile, ledger and export.

    - The profile: the three-way merge of both sides' include and exclude path lists. Each
      list keeps the merge base's paths, adds what either side added and drops what either
      side removed, so a path one side moved between the lists or dropped is not brought back
      by the other side's copy of the list.
    - The ledger, when unmerged: the three-way merge of its entries by path
      (:func:`_merged_ledger`), so the merge commit already records every path either side
      admitted and passes the commit-stage publication audit.
    - The export, when unmerged: the control for the merged profile, which depends on the
      profile alone.

    The sides come from the index stages Git leaves for an unmerged file (``:1:`` the merge
    base, ``:2:`` ours, ``:3:`` theirs), so this works the same under ``git merge``,
    ``git merge --squash``, ``git cherry-pick`` and ``git rebase``. When Git merged the profile
    cleanly during a real merge, its sides are read from ``HEAD``, ``MERGE_HEAD`` and their
    merge base instead. The refresh that follows regenerates both controls from the trusted
    inputs; these merged bytes only have to be consistent until then."""
    repo = Path(_text(worktree, "rev-parse", "--show-toplevel"))
    profile_sides = _unmerged_sides(repo, POLICY, "MERGE_PROFILE_INPUT_INVALID") or _merge_head_sides(repo)
    ledger_sides = _unmerged_sides(repo, LEDGER, "MERGE_LEDGER_INPUT_INVALID")
    export_unmerged = bool(_git(repo, "ls-files", "--unmerged", "-z", "--", EXPORT))
    if profile_sides is None and ledger_sides is None and not export_unmerged:
        raise AdmitError(
            "MERGE_PROFILE_NOT_IN_PROGRESS",
            f"--merge-profile needs {POLICY}, {LEDGER} or {EXPORT} unmerged in the index (a merge, squash "
            "merge, cherry-pick or rebase that conflicts on it) or an active git merge",
        )
    # Everything is computed and checked before anything is written, so a refusal leaves the
    # index exactly as the merge left it.
    writes: dict[str, bytes] = {}
    result: dict = {"worktree": repo, "profile": None, "ledger": None, "export": None}
    if profile_sides is not None:
        profile_raw = writes[POLICY] = _merged_profile(profile_sides)
        merged = json.loads(profile_raw)
        result.update(
            profile_sha256=hashlib.sha256(profile_raw).hexdigest(),
            include_count=len(merged["include_paths"]),
            exclude_count=len(merged["exclude_paths"]),
        )
    else:
        profile_raw = _git(repo, "show", f":{POLICY}")
    if ledger_sides is not None:
        writes[LEDGER] = _merged_ledger(ledger_sides)
        result["ledger_sha256"] = hashlib.sha256(writes[LEDGER]).hexdigest()
    if export_unmerged:
        writes[EXPORT] = _control_export(repo, profile_raw)
    targets = {path: _control_target(repo, path) for path in writes}
    # Write every control, then stage them in one `git add`: a failed write (a locked file) or
    # a failed add (a held index.lock) restores the written files and stages nothing.
    originals = {path: target.read_bytes() for path, target in targets.items() if target.is_file()}
    written: list[str] = []
    try:
        for path, raw in writes.items():
            written.append(path)
            targets[path].write_bytes(raw)
        _git(repo, "add", "--", *writes)
    except BaseException:
        for path in written:
            try:
                if path in originals:
                    targets[path].write_bytes(originals[path])
                else:
                    targets[path].unlink(missing_ok=True)
            except OSError:
                pass
        raise
    for path, key in ((POLICY, "profile"), (LEDGER, "ledger"), (EXPORT, "export")):
        result[key] = targets.get(path)
    return result


def _read_batch_file(path: Path) -> object:
    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise AdmitError("BATCH_FILE_INVALID", f"cannot read --batch JSON file {path}: {error}") from error
    return document


#: What to do when main moves under an admitted pull request and Git conflicts on its controls.
CONFLICT_PROCEDURE = (
    "If main moves and Git conflicts on the profile, ledger or export: merge origin/main; run "
    "python tools/admit_paths.py --merge-profile <worktree>, which writes and stages the three-way merge of the "
    "profile and of the ledger's entries, and the export for the merged profile; commit the merge (its ledger "
    "already records every path either side admitted, so the commit-stage publication audit passes); then run "
    "the same refresh and commit what it changes. No --rekey and no private push: the V4 delta holds on the new "
    "base."
)


def remaining_steps(result: RemainingStepsInput) -> list[str]:
    """The exact commands left after ``admit``, in order.

    One refresh on the pull request's own branch: it finds the V4 delta just written beside the
    trusted ledger, on whatever base the branch has merged, so neither the ``admit/`` branch nor
    its admission commit is needed."""
    pr = result["pr_worktree"]
    steps = []
    if not result["pushed"]:
        steps.append(f'git -C "{result["authority_root"]}" push origin main')
    steps += [
        f'cd "{pr}" && python tools/provenance_refresh.py '
        f'--trusted-ledger "{result["authority_root"] / TRUSTED_LEDGER}"',
        f'git -C "{pr}" commit -m "provenance: refresh controls after admitting {", ".join(result["paths"])}"',
        f'git -C "{pr}" push',
    ]
    return steps


def _origins(args: argparse.Namespace) -> dict[str, dict]:
    origins: dict[str, dict] = {}
    if args.origin_json is not None:
        document = json.loads(args.origin_json.read_text(encoding="utf-8"))
        if not isinstance(document, dict):
            raise AdmitError("ADMIT_ARGUMENT_INVALID", "--origin-json must map each path to its origin fields")
        origins.update(document)
    shared = {"origin_kind": args.origin_kind, "origin": args.origin, "license": args.license}
    if any(shared.values()):
        for path in args.paths:
            origins.setdefault(path, dict(shared))
    if args.binding is not None:
        for path in args.paths:
            origins.setdefault(path, {})
            origins[path].setdefault("binding", args.binding)
    return origins


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("pr_worktree", type=Path, nargs="?", help="worktree of the pull request that adds the paths")
    parser.add_argument("paths", nargs="*", help="exact new repository paths, committed at the pull request HEAD")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--batch", type=Path, help="JSON list of two or more independent pull-request admissions")
    modes.add_argument("--batch-resume", type=Path,
                       help="JSON list of entries admitted before V4; re-issue their V4 deltas from recorded "
                            "admissions")
    modes.add_argument("--merge-profile", type=Path, metavar="WORKTREE",
                       help="resolve a conflict on the controls: write and stage the three-way merge of the "
                            "profile and the ledger, and the export for the merged profile")
    modes.add_argument("--policy-delta", type=Path, metavar="WORKTREE",
                       help="issue the policy delta for a profile change that adds no path "
                            "(removed paths, exclude changes, rule changes)")
    modes.add_argument("--compose-v4", type=Path, metavar="WORKTREE",
                       help="write the union of admitted V4 deltas (--components) for the batch at WORKTREE's HEAD")
    parser.add_argument("--components", nargs="+", metavar="KEY",
                        help="--compose-v4: the admitted V4 delta names (64 hex) of the batch's pull requests")
    parser.add_argument("--approval-basis", help="the human decision, recorded verbatim (not with --rekey)")
    parser.add_argument(
        "--rekey", action="store_true",
        help="write the V4 delta and a new admission commit from the admission already recorded",
    )
    parser.add_argument(
        "--private-repo", type=Path, default=os.environ.get("NK_PRIVATE_AUTHORITY"),
        help="private authority checkout on main (default: $NK_PRIVATE_AUTHORITY)",
    )
    parser.add_argument("--base", help="exact base commit (default: merge-base of HEAD and origin/main)")
    parser.add_argument("--slug", help="record name (default: the pull request branch name without its date)")
    parser.add_argument("--date", help="record date, YYYY-MM-DD (default: today)")
    parser.add_argument("--origin-kind", help="implementation paths: " + ", ".join(
        sorted(provenance_ledger.ADMISSION_ORIGIN_KINDS)))
    parser.add_argument("--origin", help="implementation paths: reviewer's origin statement")
    parser.add_argument("--license", help="implementation paths: licence basis")
    parser.add_argument("--origin-json", type=Path,
                        help="per-path {origin_kind, origin, license, binding} overrides")
    parser.add_argument(
        "--binding", choices=provenance_ledger.POLICY_DELTA_BINDINGS,
        help="bind the paths to their origin claim (edits flow without re-admission) or also to their exact "
             "bytes (a byte-identical import); default: bytes for a third_party origin, a binary file, a VFPU "
             "table or a path the release manifest waives (which only bytes may bind), claim otherwise",
    )
    parser.add_argument("--assisted-by", help="append an Assisted-by: trailer to the commits this makes")
    parser.add_argument("--push", action="store_true", help="also push the private records to the authority main")
    args = parser.parse_args(argv)
    try:
        if args.merge_profile is not None:
            if args.pr_worktree is not None or args.paths:
                raise AdmitError("ADMIT_ARGUMENT_INVALID", "--merge-profile cannot be combined with admission arguments")
            result = merge_profile(args.merge_profile)
            if result["profile"] is not None:
                print(f"admit paths: wrote and staged the merged profile {result['profile']}")
                print(f"  profile sha256 {result['profile_sha256']}")
            if result["ledger"] is not None:
                print(f"admit paths: wrote and staged the merged ledger {result['ledger']}")
                print(f"  ledger sha256 {result['ledger_sha256']}")
            if result["export"] is not None:
                print(f"admit paths: wrote and staged the export for the merged profile {result['export']}")
            print("  next: commit the merge, then run the refresh and commit what it changes")
            return 0

        if args.compose_v4 is not None:
            if args.pr_worktree is not None or args.paths or args.approval_basis or args.rekey or args.slug \
                    or args.origin_kind or args.origin or args.license or args.origin_json is not None \
                    or args.binding is not None:
                raise AdmitError("ADMIT_ARGUMENT_INVALID", "--compose-v4 records no decision; pass only "
                                 "--base, --components, --private-repo, --assisted-by and --push")
            if not args.base or not args.components:
                raise AdmitError("ADMIT_ARGUMENT_INVALID", "--compose-v4 needs --base and --components")
            if args.private_repo is None:
                raise AdmitError("AUTHORITY_REQUIRED", "pass --private-repo or set NK_PRIVATE_AUTHORITY")
            result = compose_policy_delta_v4(
                worktree=args.compose_v4, base=args.base, components=args.components,
                private_repo=args.private_repo, assisted_by=args.assisted_by, push=args.push,
            )
            print(f"admit paths: composed V4 policy delta {result['key']} from {len(result['components'])} "
                  f"components on base {result['base']}")
            for key, values in result["delta"].items():
                if values:
                    print(f"  {key}: {', '.join(values)}")
            print(f"  private records ({'pushed' if result['pushed'] else 'committed locally'} at "
                  f"{result['private_commit'][:12]}):")
            for record in result["records"]:
                print(f"    {record}")
            if not result["pushed"]:
                print(f'\nLeft to do: git -C "{result["authority_root"]}" push origin main')
            return 0

        if args.components:
            raise AdmitError("ADMIT_ARGUMENT_INVALID", "--components is only for --compose-v4")

        if args.policy_delta is not None:
            if args.pr_worktree is not None or args.paths or args.rekey or args.slug or args.origin_kind \
                    or args.origin or args.license or args.origin_json is not None or args.binding is not None:
                raise AdmitError("ADMIT_ARGUMENT_INVALID", "--policy-delta cannot be combined with admission arguments")
            if args.private_repo is None:
                raise AdmitError("AUTHORITY_REQUIRED", "pass --private-repo or set NK_PRIVATE_AUTHORITY")
            result = issue_policy_delta(
                pr_worktree=args.policy_delta, private_repo=args.private_repo,
                approval_basis=args.approval_basis, base=args.base, assisted_by=args.assisted_by, push=args.push,
            )
            print(f"admit paths: issued a V{result['schema_version']} policy delta on base {result['base']}")
            for key, values in result["delta"].items():
                if values:
                    print(f"  {key}: {', '.join(values)}")
            print(f"  private records ({'pushed' if result['pushed'] else 'committed locally'} at "
                  f"{result['private_commit'][:12]}):")
            for record in result["records"]:
                print(f"    {record}")
            if not result["pushed"]:
                print(f'\nLeft to do: git -C "{result["authority_root"]}" push origin main')
            print("The V4 delta stays valid when unrelated profile changes land; re-issue it only if one of its "
                  "removed or excluded paths, or a changed rule field, was changed on main too.")
            return 0

        if args.batch is not None or args.batch_resume is not None:
            if args.pr_worktree is not None or args.paths or args.approval_basis or args.rekey or args.slug \
                    or args.origin_kind or args.origin or args.license or args.origin_json is not None \
                    or args.binding is not None:
                raise AdmitError("ADMIT_ARGUMENT_INVALID", "batch modes cannot be combined with single-admission arguments")
            if args.private_repo is None:
                raise AdmitError("AUTHORITY_REQUIRED", "pass --private-repo or set NK_PRIVATE_AUTHORITY")
            resuming = args.batch_resume is not None
            batch_path = args.batch_resume if resuming else args.batch
            assert batch_path is not None
            result = admit_batch(
                batch=_read_batch_file(batch_path), private_repo=args.private_repo, base=args.base,
                date=args.date, assisted_by=args.assisted_by, push=args.push, resume=resuming,
            )
            action = "re-issued V4 deltas for" if resuming else "admitted"
            print(f"admit paths: {action} {len(result['entries'])} pull requests on shared base {result['base']}")
            print(f"  wrote {result['delta_count']} V4 policy deltas, valid in any landing order")
            print(f"  private records ({'pushed' if result['pushed'] else 'committed locally'} at "
                  f"{result['private_commit'][:12]}):")
            for record in result["records"]:
                print(f"    {record}")
            print("\nLeft to do, in order:")
            number = 1
            if not result["pushed"]:
                authority_root = result["entries"][0]["authority_root"]
                print(f'  {number}. git -C "{authority_root}" push origin main')
                number += 1
            for entry in result["entries"]:
                steps_input = cast(
                    RemainingStepsInput, {**entry, "pushed": True}
                )  # admit_batch constructs every entry with these required fields.
                for step in remaining_steps(steps_input):
                    print(f"  {number}. {step}")
                    number += 1
            print(CONFLICT_PROCEDURE)
            return 0

        if args.pr_worktree is None or not args.paths:
            raise AdmitError("ADMIT_ARGUMENT_INVALID", "pass <pr-worktree> and at least one path, or use --batch/--merge-profile")
        if args.private_repo is None:
            raise AdmitError("AUTHORITY_REQUIRED", "pass --private-repo or set NK_PRIVATE_AUTHORITY")
        admission_result = admit(
            pr_worktree=args.pr_worktree, paths=args.paths, approval_basis=args.approval_basis,
            private_repo=args.private_repo, base=args.base, slug=args.slug, date=args.date,
            origins=_origins(args), assisted_by=args.assisted_by, push=args.push, rekey=args.rekey,
        )
    except (AdmitError, RefreshError) as error:
        print(f"admit paths: {error.code}: {error}", file=sys.stderr)
        return 1
    print(f"admit paths: admitted {len(admission_result['paths'])} path(s) on base {admission_result['base']}")
    for statement in admission_result["statements"]:
        print(f"  {statement['path']}: {statement['classification']} (bound to its "
              f"{'bytes' if statement_binding(statement) == 'bytes' else 'claim'})")
    print(f"  candidate profile sha256 {admission_result['candidate_policy_sha256']}")
    print(f"  V4 policy delta {admission_result['policy_delta_record']}")
    print(f"  private records ({'pushed' if admission_result['pushed'] else 'committed locally'} at "
          f"{admission_result['private_commit'][:12]}):")
    for record in admission_result["records"]:
        print(f"    {record}")
    print(f"  admission commit {admission_result['admission_commit']} on local branch {admission_result['admit_branch']}")
    print("\nLeft to do, in order:")
    for number, step in enumerate(remaining_steps(admission_result), 1):
        print(f"  {number}. {step}")
    print(CONFLICT_PROCEDURE)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
