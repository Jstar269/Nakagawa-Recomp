#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Audit the prospective, tracked Git tree or candidate release directory before publication."""

from __future__ import annotations

import argparse
import ast
from collections import Counter
import csv
from dataclasses import asdict, dataclass, field as dataclass_field, replace
import hashlib
import io
import json
import os
import posixpath
import fnmatch
from functools import partial
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
from typing import IO, Callable, Iterable, Literal, Mapping, NoReturn, Sequence, overload
import unicodedata
import zipfile
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
from nk_core.git_isolation import isolated_git_env as _isolated_git_env  # noqa: E402
from publication_policy import (  # noqa: E402
    INCLUDED,
    Policy,
    PolicyError,
    Resolution,
    load_policy,
)
from provenance_ledger import claims_ledger_bytes, is_claims_ledger  # noqa: E402
from public_export import content_digest as export_content_digest  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent

TOOL_VERSION = "0.4.0"
SCHEMA_VERSION = "1.2.0"

#: Canonical publication-eligibility policy. This is the authoritative source for
#: "may this path be published"; the auditor consumes it directly rather than
#: re-deriving eligibility from path prefixes.
#: Resolved from ROOT at call time, not bound at import. Tests patch ROOT to a
#: hermetic fixture repository, and a constant captured at import would silently
#: keep pointing the gate at the real repository's policy.
def default_policy_path() -> Path:
    return ROOT / "assets" / "public_source_profile.json"


# Which bytes an audit actually reads. The path set always comes from Git (or from a
# materialized candidate directory); this selects the *content* behind each path, and
# the three answers are genuinely different trees:
#
#   index      the staged blob behind every tracked path. This is what a commit would
#              publish, so it is the correct source for pre-commit / pre-push and for
#              the release-export gate, and unstaged working-tree edits are invisible
#              to it by design (see test_hermetic_git_index_vs_working_tree_contract).
#   worktree   the bytes on disk right now. This is what a developer means by "audit my
#              tree", so it is the correct source for an interactive aggregate gate.
#   candidate  a materialized export directory with no Git index to consult.
#
# A run must say which one it used: reporting "publication audit: OK" without naming the
# content source is how a green aggregate gate came to describe bytes nobody had checked.
CONTENT_INDEX = "index"
CONTENT_WORKTREE = "worktree"
CONTENT_CANDIDATE = "candidate"
CONTENT_COMMITTED = "committed"

PROVENANCE_LEDGER_REL = "assets/public_provenance_ledger.json"
PROVENANCE_CLASSES = frozenset({
    "project_authored_attested",
    "upstream_derived",
    "generated_from_public_source",
    "synthetic_fixture",
    "public_factual_metadata",
    "reviewed_configuration",
    "reviewed_documentation",
    "reviewed_other",
    "unresolved",
})

FORBIDDEN_PREFIXES = (
    "build/",
    "cache/",
    "docs/opengrip_ref/",
    "docs/symbol_ref/",
    "fs/",
    "keys/",
    "logs/",
    "memstick/",
    "opengrip_ref/",
    "OpenGrip_For_Inspiration/",
    "oracle/",
    "original_game/",
    "place_game_here/",
    "third_party/ghidra/exports/",
    "third_party/ghidra/projects/",
)
FORBIDDEN_EXTENSIONS = {
    ".at3",
    ".bin",
    ".chd",
    ".cso",
    ".dax",
    ".dmp",
    ".edat",
    ".elf",
    ".gim",
    ".iso",
    ".nkcap",
    ".pbp",
    ".pmf",
    ".prx",
    ".psar",
    ".psess",
    ".sfo",
    ".sqlite",
    ".trace",
    ".vag",
    ".zso",
}
REQUIRED_PATHS = (
    "LICENSE",
    "NOTICE.md",
    "README.md",
    "AGENTS.md",
)
SOURCE_EXTENSIONS = {".c", ".h", ".py", ".sh"}
SPDX_PROVENANCE_SOURCE_EXTENSIONS = SOURCE_EXTENSIONS | {
    ".bat", ".cjs", ".cmd", ".cpp", ".css", ".frag", ".go", ".inc",
    ".java", ".js", ".jsx", ".mjs", ".mk", ".mts", ".ps1", ".rs",
    ".s", ".scss", ".ts", ".tsx", ".vert",
}
SPDX_PROVENANCE_SOURCE_NAMES = frozenset({"CMakeLists.txt", "Makefile"})
KEY_NAME = re.compile(r"(?:kirk|amctrl|pgd|key|vkey|seed|iv|secret|token)", re.IGNORECASE)
HEX_16_BYTES = re.compile(r"^[0-9a-fA-F]{32}$")
#: Local-only KeyStore files (issue #295) can never be committed or packaged. An APK
#: signing keystore is named for its binary format (JKS, PKCS#12) or by its role, so it
#: gets the same class even when the file name carries no "key" vocabulary.
KEY_FILE_NAME = re.compile(
    r"keystore|keyfile|key[_-]file|key[_-]store|psp[_-]keys?|kirk[_-]keys?|"
    r"^keys\.(?:json|txt|bin|dat)$|\.(?:key|keys)$|\.(?:jks|p12|pfx|keystore)$",
    re.IGNORECASE,
)
#: The name class only applies to data-shaped suffixes; source and prose
#: files (for example an engine file named nk_psp_keystore.c) may carry the
#: vocabulary without being a key file.
KEY_FILE_DATA_SUFFIXES = {
    "", ".json", ".txt", ".bin", ".dat", ".cfg", ".conf", ".ini",
    ".key", ".keys", ".pem", ".jks", ".keystore", ".p12", ".pfx", ".properties",
}
#: The one reviewed table of public game-decryption keys (AGENTS.md section 5):
#: the PPSSPP tag tables Nakagawa uses to
#: decrypt a game the user owns. Its bytes are admitted exactly, like every public
#: path; a key literal anywhere else still fails, and so does a copy of this file
#: under another name.
PUBLIC_GAME_KEY_TABLE_PATHS = frozenset({"src/core/nk_psp_builtin_keys.c"})
#: Every loadable KeyStore names this format; a tracked copy carries key material.
KEYSTORE_CONTENT_MARKER = "nakagawa-psp-keystore"
#: Source and prose files may legitimately name the KeyStore format itself.
KEYSTORE_MARKER_TEXT_EXEMPT = {".c", ".h", ".py", ".md"}

# A drive path's separator is one backslash or a run of them: JSON, C and Python string
# literals store each separator doubled, and that is the form a path takes in a committed
# manifest or settings file. A UNC path is matched in its plain form only: tracked native
# tests spell synthetic shares and named-pipe device paths as escaped C literals.
WINDOWS_USER_PATH = re.compile(
    r"[a-zA-Z]:\\+(?:" + r"Us" + r"ers|Documents and Settings)\\+[^\s\\/]+",
    re.IGNORECASE,
)
POSIX_USER_PATH = re.compile(r"/(?:" + r"ho" + r"me|Us" + r"ers)/[^\s/]+")
MAC_USER_PATH = re.compile(r"/(?:" + r"Us" + r"ers)/[^\s/]+")
WSL_USER_PATH = re.compile(r"/mnt/[a-z]/(?:" + r"Us" + r"ers)/[^\s/]+")
UNC_PATH = re.compile(r"\\\\[a-zA-Z0-9_.-]+\\[a-zA-Z0-9_.-]+")
ONEDRIVE_PATH = re.compile(
    r"\bOne" + r"Drive\b(?:\s*-\s*[^/\\]+)?",
    re.IGNORECASE,
)
TEMP_PATH = re.compile(
    r"(?:/tm" + r"p/|/var/tm" + r"p/|[a-zA-Z]:\\+(?:[^\s\\/]+\\+)*(?:Windows\\+Te" + r"mp|AppData\\+Local\\+Te" + r"mp)\\+)[a-zA-Z0-9_.-]+",
    re.IGNORECASE,
)


def _private_root_spellings(root: str) -> set[str]:
    """A private root in its slash, backslash and escaped-backslash spellings.

    JSON, C and Python literals store each backslash doubled, so a root named in a
    committed manifest or settings file appears with doubled separators.
    """
    backslashed = root.replace("/", "\\")
    return {root, root.replace("\\", "/"), backslashed, backslashed.replace("\\", "\\\\")}

#: Technical debt management ceilings (Finding 11 O-11).
#: Ceilings are non-increasing: counts must not rise without explicit budget edit and rationale.
DEBT_BUDGETS: dict[str, int] = {
    "ruff_select_rule_families": 4,
    "first_party_todos": 7,
    "powershell_silently_continue": 49,
}

#: Per-script SilentlyContinue ceilings. The debt check enforces each entry, and a
#: tracked script missing from this map may not use SilentlyContinue at all, so the
#: total ceiling above is the sum of these entries.
POWERSHELL_SILENTLY_CONTINUE_INVENTORY: dict[str, int] = {
    "tools/copy_build_assets.ps1": 3,
    "tools/nk_manager.ps1": 24,
    "tools/nk_safety.ps1": 11,
    "tools/test_manager_safety.ps1": 3,
    "tools/test_visual_oracle.ps1": 3,
    "tools/title_manager_plan.ps1": 4,
    "tools/vulkan_sdk.ps1": 1,
}

#: A script that is moving keeps its ceiling at its new path (new path -> inventory key). The
#: trusted audit of a pull request is the default branch's copy, so the new path has to be
#: known here before the move lands; the move itself renames the inventory key, empties this
#: map and renames the script's label on the total-ceiling finding in
#: ``_debt_budget_findings``. Empty: no script is moving.
POWERSHELL_SILENTLY_CONTINUE_MOVES: dict[str, str] = {}

# A `uses:` key, not the tail of another key such as `statuses: write`.
ACTION_USE = re.compile(r"(?<![\w-])uses:\s*([^\s#]+)")
FULL_SHA_ACTION = re.compile(r"^[a-zA-Z0-9_.-]+/[a-zA-Z0-9_.-]+(?:/[a-zA-Z0-9_.-]+)*@[0-9a-fA-F]{40}$")
MARKDOWN_LINK = re.compile(r"\[[^\]]+\]\(([^)]+)\)")

DANGEROUS_UNICODE_CHARS = {
    "\u202a", "\u202b", "\u202c", "\u202d", "\u202e",  # Bidi overrides
    "\u2066", "\u2067", "\u2068", "\u2069",          # Bidi isolates
    "\u200b", "\u200c", "\u200d",                    # Zero-width chars
    "\ufeff",                                         # BOM
}

RESERVED_WIN_NAMES = {
    "con", "prn", "aux", "nul",
    "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
    "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9",
}

# VCS metadata directories that are scaffolding of a materialized candidate
# (e.g. build_public_export.py initializes a fresh Git repository in the
# export) rather than release content. They are never tracked by Git itself,
# so they must not be scanned as candidate files.
_VCS_METADATA_DIRS = {".git", ".hg", ".svn"}


@dataclass(frozen=True)
class Finding:
    code: str
    path: str
    detail: str


@dataclass(frozen=True)
class GitEntry:
    mode: str
    sha: str
    stage: str
    path: str
    kind: str
    working_mode: str = ""


@dataclass
class FileSemantics:
    path: str
    mode: str
    working_mode: str
    index_sha: str
    size: int
    sha256: str
    kind: str
    text_binary: str
    magic: str
    provenance_class: str
    license_expression: str
    notice_owner: str
    generated_source: str
    release_disposition: str
    public_scope_included: bool
    status: str
    findings: list[str]


def is_git_lfs_pointer(text: str) -> bool:
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    if not lines or lines[0] != "version https://git-lfs.github.com/spec/v1":
        return False
    has_oid = any(line.startswith("oid sha256:") and len(line.split(":")[-1].strip()) == 64 for line in lines)
    has_size = any(line.startswith("size ") and line.split(" ", 1)[-1].strip().isdigit() for line in lines)
    return has_oid and has_size


def parse_secret_scan_report(report_path: Path) -> list[Finding]:
    """Parse a Betterleaks/Gitleaks-compatible JSON report without echoing secrets.

    Betterleaks deliberately keeps the report shape compatible with the older
    Gitleaks JSON output.  The publication audit therefore consumes the
    neutral schema and emits neutral finding codes; callers do not need to
    know which compatible scanner produced the report.
    """
    if not report_path.is_file():
        return [Finding("SECRET_SCAN", str(report_path), "secret scanner report file not found")]
    findings = []
    try:
        with report_path.open("r", encoding="utf-8") as stream:
            leaks = json.load(stream)
        if not isinstance(leaks, list):
            # A crashed scanner, a format change or a SARIF/object report would otherwise read as
            # a clean scan: only a JSON list of leak objects is a report this gate understands.
            return [
                Finding(
                    "SECRET_SCAN_PARSE",
                    str(report_path),
                    f"secret scanner report root is {type(leaks).__name__}, not a JSON list of leaks",
                )
            ]
        for index, leak in enumerate(leaks):
            if not isinstance(leak, dict):
                findings.append(
                    Finding(
                        "SECRET_SCAN_PARSE",
                        str(report_path),
                        f"secret scanner report entry {index} is {type(leak).__name__}, not a JSON object",
                    )
                )
                continue
            rule_id = leak.get("RuleID", leak.get("ruleID", "unknown-rule"))
            file_p = str(leak.get("File", leak.get("file", "unknown-file")))
            start_line = leak.get("StartLine", leak.get("startLine", 0))
            commit_val = leak.get("Commit", leak.get("commit", "uncommitted"))
            detail = f"Rule: {rule_id}; Line: {start_line}; Commit: {commit_val} [REDACTED]"
            findings.append(Finding("SECRET_SCAN_LEAK", file_p, detail))
    except Exception as exc:
        findings.append(Finding("SECRET_SCAN_PARSE", str(report_path), f"failed to parse secret scanner report: {exc}"))
    return findings


def isolated_git_env(root: Path | None = None) -> dict[str, str]:
    """The shared isolated Git environment, plus ``safe.bareRepository=explicit``.

    A directory this tool audits can be shaped like a bare repository (``HEAD``, ``objects/``,
    ``refs/``, ``config`` at its root): a committed tree is written out file by file, and a
    candidate root is whatever the caller built. Git would discover such a directory as a
    repository and read its ``config``, whose ``core.worktree`` and ``core.excludesFile`` change
    what Git reports and whose ``core.fsmonitor`` names a command Git runs. With the setting, Git
    uses a bare repository only when one is named explicitly, which this tool never does.
    """
    env: dict[str, str] = _isolated_git_env(root=root)
    count = int(env.get("GIT_CONFIG_COUNT", "0"))
    env[f"GIT_CONFIG_KEY_{count}"] = "safe.bareRepository"
    env[f"GIT_CONFIG_VALUE_{count}"] = "explicit"
    env["GIT_CONFIG_COUNT"] = str(count + 1)
    return env


def _git_output(cmd: list[str], repo_root: Path = ROOT) -> str:
    res = subprocess.run(
        ["git", *cmd],
        cwd=repo_root,
        env=isolated_git_env(root=repo_root),
        capture_output=True,
        check=False,
    )
    if res.returncode != 0:
        err = res.stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"git {' '.join(cmd)} failed: {err}")
    return res.stdout.decode("utf-8", errors="replace")


GITATTRIBUTES_REL = ".gitattributes"


def _parse_gitattributes_lfs_patterns(text: str) -> set[str]:
    """Extract the path patterns this file declares for Git LFS.

    Only an exact ``filter=lfs`` attribute token counts; substring matches such
    as ``subfilter=lfs`` are a different attribute and must not be silently
    treated as an LFS declaration.
    """
    patterns = set()
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        if len(parts) >= 2 and any(part == "filter=lfs" for part in parts[1:]):
            patterns.add(parts[0])
    return patterns


def _read_git_lfs_attributes(
    repo_root: Path = ROOT,
    entries: list[GitEntry] | None = None,
    content_map: dict[str, tuple[bytes | None, str | None]] | None = None,
    content_source: str = CONTENT_INDEX,
) -> tuple[set[str], list[Finding]]:
    """Read ``.gitattributes`` from the SAME selected content source as the audit.

    The attribute policy decides tracked-entry findings (``LFS_MISMATCH`` and
    ``LFS_UNTRACKED_POINTER``), so reading it from the raw filesystem while the
    audited bytes come from the index would be a mixed-tree seam: an index-vs-
    worktree divergence in ``.gitattributes`` could silently change the verdict.
    The three sources therefore read it exactly like every other control file:

    * ``index`` -- the staged blob behind ``.gitattributes`` (disk edits are
      invisible, matching how indexed file content is read);
    * ``worktree`` / ``candidate`` / ``committed`` -- the materialized bytes
      under *repo_root*.

    A ``.gitattributes`` that is part of the audited source but cannot be read
    or decoded fails closed with ``GITATTRIBUTES_UNREADABLE``; an absent file
    means no declared LFS policy and yields an empty pattern set without a
    finding.
    """

    def _disk_read() -> tuple[bytes | None, Finding | None]:
        path = repo_root / GITATTRIBUTES_REL
        listed = entries is not None and GITATTRIBUTES_REL in {entry.path for entry in entries}
        if not path.exists():
            if listed:
                return None, Finding(
                    "GITATTRIBUTES_UNREADABLE", GITATTRIBUTES_REL,
                    "declared attribute policy is listed in the audited source but missing on disk",
                )
            return None, None
        try:
            return path.read_bytes(), None
        except OSError as error:
            return None, Finding(
                "GITATTRIBUTES_UNREADABLE", GITATTRIBUTES_REL,
                f"declared attribute policy cannot be read: {error}",
            )

    raw: bytes | None = None
    if content_source == CONTENT_INDEX:
        if content_map is not None and GITATTRIBUTES_REL in content_map:
            cached, read_error = content_map[GITATTRIBUTES_REL]
            if cached is None:
                return set(), [Finding(
                    "GITATTRIBUTES_UNREADABLE", GITATTRIBUTES_REL,
                    f"declared attribute policy cannot be read from the index: "
                    f"{read_error or 'missing'}",
                )]
            raw = cached
        else:
            # Not among the audited entries (selected-file helper) or no cache
            # supplied: resolve the staged blob directly so the patterns still
            # come from the index, never from worktree edits.
            try:
                listing = _git_output(
                    ["ls-files", "-s", "--", GITATTRIBUTES_REL], repo_root=repo_root
                ).split()
            except RuntimeError:
                # No usable index (a real index audit has already driven Git
                # successfully to build `entries`, so this only fires for
                # in-process helper calls on a non-Git fixture root). There the
                # filesystem is the only coherent source; read it fail closed.
                raw, disk_finding = _disk_read()
                if disk_finding is not None:
                    return set(), [disk_finding]
            else:
                if not listing:
                    # Not part of the audited index; untracked disk copies are
                    # outside an index audit's content source.
                    return set(), []
                res = subprocess.run(
                    ["git", "cat-file", "blob", listing[1]],
                    cwd=repo_root,
                    env=isolated_git_env(root=repo_root),
                    capture_output=True,
                    check=False,
                )
                if res.returncode != 0:
                    return set(), [Finding(
                        "GITATTRIBUTES_UNREADABLE", GITATTRIBUTES_REL,
                        "git cat-file failed to read the indexed attribute policy blob",
                    )]
                raw = res.stdout
    else:
        raw, disk_finding = _disk_read()
        if disk_finding is not None:
            return set(), [disk_finding]

    if raw is None:
        return set(), []
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError as error:
        return set(), [Finding(
            "GITATTRIBUTES_UNREADABLE", GITATTRIBUTES_REL,
            f"declared attribute policy cannot be parsed: {error}",
        )]
    return _parse_gitattributes_lfs_patterns(text), []


def _is_contained_in_root(path: Path | str, root: Path | str) -> bool:
    """Verify that path physically resolves strictly inside root.

    Uses os.path.realpath to resolve all symlinks, NTFS junctions, 8.3 short-name
    aliases, and reparse points, then asserts canonical prefix containment.
    """
    try:
        resolved_path = os.path.realpath(path)
        resolved_root = os.path.realpath(root)
        common = os.path.commonpath([resolved_path, resolved_root])
        return os.path.normcase(common) == os.path.normcase(resolved_root)
    except (ValueError, OSError):
        return False


def _is_host_junction(path: Path) -> bool:
    """True for an NTFS junction, as distinct from a symlink.

    A symlink's target text is tracked content -- it is literally the blob Git
    stores and would publish -- so it is auditable. A junction is host state
    Git never records, and its target is an absolute local path, so it must not
    be treated as content. ``os.path.isjunction`` exists only on newer Pythons
    and only reports true on Windows.
    """
    isjunction = getattr(os.path, "isjunction", None)
    if isjunction is None:
        return False
    try:
        return bool(isjunction(path)) and not path.is_symlink()
    except OSError:
        return False


def _filesystem_link_on_path(path: Path, root: Path | None = None) -> Path | None:
    """Return the first symlink or host directory-link on *path*, if any.

    ``os.walk(..., followlinks=False)`` prunes POSIX directory symlinks, but on
    Windows an NTFS junction is not reported by ``Path.is_symlink()`` and the
    walk otherwise descends through it.  Keep that host distinction behind one
    seam so every audit path uses the same fail-closed link classification.  A
    root also makes Git-reported descendants safe: Git may enumerate a regular
    file below a junction even though the final file is not itself a link.
    """
    candidates = [path]
    if root is not None:
        root_absolute = root.absolute()
        try:
            relative = path.absolute().relative_to(root_absolute)
        except ValueError as error:
            raise RuntimeError(f"audit path escapes root: {path}") from error
        current = root_absolute
        candidates = [current]
        for part in relative.parts:
            current /= part
            candidates.append(current)

    isjunction = getattr(os.path, "isjunction", None)
    for candidate in candidates:
        if candidate.is_symlink() or (isjunction is not None and isjunction(candidate)):
            return candidate
        if root is not None and not _is_contained_in_root(candidate, root):
            return candidate
    return None


def _get_git_entries(
    tracked_only: bool = False,
    repo_root: Path = ROOT,
    content_source: str = CONTENT_INDEX,
) -> list[GitEntry]:
    raw_ls = _git_output(["ls-files", "-s", "-z"], repo_root=repo_root)
    entries: list[GitEntry] = []
    # Positions in `entries` of indexed blobs to probe for an LFS pointer, read
    # afterwards through one `git cat-file --batch` rather than one git process
    # per file.
    indexed_probes: list[int] = []

    if raw_ls:
        for item in raw_ls.split("\0"):
            if not item:
                continue
            # ``<mode> SP <sha> SP <stage> TAB <path>``: the path is everything after
            # the tab, leading whitespace included.
            meta, tab, rel_path = item.partition("\t")
            fields = meta.split(" ")
            if tab and len(fields) == 3:
                mode, sha, stage = fields
                kind = "file"
                if mode == "120000":
                    kind = "symlink"
                elif mode == "160000":
                    kind = "gitlink"
                elif mode == "100755":
                    kind = "executable"

                full_p = repo_root / rel_path
                working_mode = ""
                if _filesystem_link_on_path(full_p, repo_root) is not None:
                    working_mode = "120000"
                elif full_p.is_file():
                    st = full_p.stat()
                    working_mode = "100755" if (st.st_mode & 0o111) else "100644"
                    if kind == "file" and content_source == CONTENT_WORKTREE:
                        probe = GitEntry(mode, sha, stage, rel_path, kind)
                        raw_blob, _ = read_candidate_file(probe, repo_root)
                        txt = _decode_text_safe(raw_blob)
                        if txt and is_git_lfs_pointer(txt):
                            kind = "lfs_pointer"
                    elif kind == "file":
                        indexed_probes.append(len(entries))

                entries.append(
                    GitEntry(
                        mode=mode,
                        sha=sha,
                        stage=stage,
                        path=rel_path,
                        kind=kind,
                        working_mode=working_mode,
                    )
                )

    if indexed_probes:
        # The batch result is keyed by path. An unmerged index lists one path at
        # several stages, so a repeated path is read one stage at a time instead.
        stages = Counter(entries[position].path for position in indexed_probes)
        blobs = read_indexed_blobs_batch(
            [entries[position] for position in indexed_probes if stages[entries[position].path] == 1],
            repo_root,
        )
        for position in indexed_probes:
            probe = entries[position]
            raw_blob = (blobs[probe.path][0] if stages[probe.path] == 1
                        else read_indexed_blob(probe, repo_root)[0])
            txt = _decode_text_safe(raw_blob)
            if txt and is_git_lfs_pointer(txt):
                entries[position] = replace(probe, kind="lfs_pointer")

    if not tracked_only:
        raw_others = _git_output(["ls-files", "-o", "--exclude-standard", "-z"], repo_root=repo_root)
        if raw_others:
            tracked_paths = {e.path for e in entries}
            for rel_path in raw_others.split("\0"):
                if not rel_path or rel_path in tracked_paths:
                    continue
                full_p = repo_root / rel_path
                mode_str = "100644"
                kind = "file"
                link_path = _filesystem_link_on_path(full_p, repo_root)
                if link_path is not None:
                    link_rel = link_path.relative_to(repo_root).as_posix()
                    if link_rel not in tracked_paths:
                        entries.append(
                            GitEntry(
                                mode="120000",
                                sha="",
                                stage="0",
                                path=link_rel,
                                kind="symlink",
                                working_mode="120000",
                            )
                        )
                        tracked_paths.add(link_rel)
                    continue
                elif full_p.is_file():
                    if full_p.stat().st_mode & 0o111:
                        mode_str = "100755"
                        kind = "executable"
                    raw_bytes, _ = read_indexed_blob(GitEntry(mode_str, "", "0", rel_path, kind), repo_root)
                    txt = _decode_text_safe(raw_bytes)
                    if txt and is_git_lfs_pointer(txt):
                        kind = "lfs_pointer"
                entries.append(
                    GitEntry(
                        mode=mode_str,
                        sha="",
                        stage="0",
                        path=rel_path,
                        kind=kind,
                        working_mode=mode_str,
                    )
                )

    return sorted(entries, key=lambda e: e.path.lower())


def _get_filesystem_entries(repo_root: Path) -> list[GitEntry]:
    """Describe a materialized candidate directory without consulting Git index."""
    if _filesystem_link_on_path(repo_root) is not None:
        raise RuntimeError(f"candidate root must not be a filesystem link: {repo_root}")
    entries: list[GitEntry] = []
    for directory, dirnames, filenames in os.walk(repo_root, followlinks=False):
        base = Path(directory)
        # Prune VCS metadata directories before descending into them.
        dirnames[:] = [name for name in dirnames if name not in _VCS_METADATA_DIRS]
        for name in list(dirnames):
            path = base / name
            if _filesystem_link_on_path(path, repo_root) is not None:
                rel = path.relative_to(repo_root).as_posix()
                entries.append(GitEntry("120000", "", "0", rel, "symlink", working_mode="120000"))
                dirnames.remove(name)
        for name in filenames:
            path = base / name
            rel = path.relative_to(repo_root).as_posix()
            mode = "100644"
            kind = "file"
            if _filesystem_link_on_path(path, repo_root) is not None:
                mode = "120000"
                kind = "symlink"
            elif path.stat().st_mode & 0o111:
                mode = "100755"
                kind = "executable"
            raw_bytes, _ = read_candidate_file(GitEntry(mode, "", "0", rel, kind, working_mode=mode), repo_root)
            text_value = _decode_text_safe(raw_bytes)
            if text_value and is_git_lfs_pointer(text_value):
                kind = "lfs_pointer"
            entries.append(GitEntry(mode, "", "0", rel, kind, working_mode=mode))
    entries = _prune_gitignored_untracked(entries, repo_root)
    return sorted(entries, key=lambda entry: entry.path.lower())


def _committed_entries(audit_root: Path, tree_entries: list[tuple[str, str, str]]) -> list[GitEntry]:
    """Describe a committed tree written out by `_materialize_committed_tree`, from the tree's own list.

    The list is ``git ls-tree``'s, never a walk of ``audit_root``: a walk skips VCS metadata
    directory names (``.hg``, ``.svn``) and honours ignore rules, and every entry of a commit is
    content to audit. The directory must hold exactly those files and nothing else.
    """
    expected = {path for path, _mode, _object_id in tree_entries}
    written: set[str] = set()
    for directory, _dirnames, filenames in os.walk(audit_root, followlinks=False):
        for name in filenames:
            written.add((Path(directory) / name).relative_to(audit_root).as_posix())
    if written != expected:
        extra = sorted(written - expected)[:5]
        missing = sorted(expected - written)[:5]
        raise RuntimeError(f"written committed tree differs from git ls-tree: extra {extra}, missing {missing}")
    entries: list[GitEntry] = []
    for path, mode, _object_id in tree_entries:
        kind = "executable" if mode == "100755" else "file"
        raw_bytes, _ = read_candidate_file(GitEntry(mode, "", "0", path, kind, working_mode=mode), audit_root)
        text_value = _decode_text_safe(raw_bytes)
        if text_value and is_git_lfs_pointer(text_value):
            kind = "lfs_pointer"
        entries.append(GitEntry(mode, "", "0", path, kind, working_mode=mode))
    return sorted(entries, key=lambda entry: entry.path.lower())


# Tool caches a candidate walk may skip. The candidate's own ignore rules alone never remove a
# file: an exported file its .gitignore matches (``git add .`` leaves it untracked in the export
# repository) is still release content and must be audited.
CANDIDATE_TOOL_CACHE_DIRS = frozenset({"__pycache__", ".pytest_cache", ".mypy_cache", ".ruff_cache"})


def _is_tool_cache_path(rel_path: str) -> bool:
    return any(part in CANDIDATE_TOOL_CACHE_DIRS for part in rel_path.split("/")[:-1])


def _prune_gitignored_untracked(entries: list[GitEntry], repo_root: Path) -> list[GitEntry]:
    """Drop untracked tool-cache files the candidate's own .gitignore excludes.

    A materialized candidate is itself a working tree (the export generator
    initializes a fresh Git repository in it), so contributor tooling can
    leave gitignored scaffolding behind (e.g. ``.ruff_cache/`` after running
    pre-commit). Such files are not release content; the candidate walk
    skips them instead of reporting their binary internals as unknown.
    Only files below a ``CANDIDATE_TOOL_CACHE_DIRS`` directory are pruned,
    and only when untracked and ignored: any other ignored file stays in the
    audit, since the candidate's .gitignore is candidate-controlled. Tracked
    files are never pruned, even if a pattern happens to match them.
    """
    if not any(_is_tool_cache_path(entry.path) for entry in entries):
        return entries
    try:
        tracked = subprocess.run(
            ["git", "ls-files", "-z", "--cached"],
            cwd=repo_root,
            env=isolated_git_env(root=repo_root),
            capture_output=True,
            check=False,
            timeout=30,
        )
    except (OSError, subprocess.TimeoutExpired):
        return entries
    if tracked.returncode != 0:
        return entries
    tracked_paths = {p.decode("utf-8", errors="replace") for p in tracked.stdout.split(b"\x00") if p}
    candidates = [e for e in entries if e.path not in tracked_paths and _is_tool_cache_path(e.path)]
    if not candidates:
        return entries
    stdin_data = "\n".join(e.path for e in candidates).encode("utf-8")
    try:
        ignored = subprocess.run(
            ["git", "check-ignore", "--no-index", "--stdin"],
            cwd=repo_root,
            env=isolated_git_env(root=repo_root),
            input=stdin_data,
            capture_output=True,
            check=False,
            timeout=30,
        )
    except (OSError, subprocess.TimeoutExpired):
        return entries
    if ignored.returncode not in (0, 1):
        return entries
    ignored_paths = {p.decode("utf-8", errors="replace") for p in ignored.stdout.splitlines() if p}
    if not ignored_paths:
        return entries
    kept = [e for e in entries if e.path not in ignored_paths]
    return kept


def read_indexed_blob(
    entry: GitEntry,
    repo_root: Path = ROOT,
) -> tuple[bytes | None, str | None]:
    """Read exact byte content of a Git index entry via git cat-file -p <sha>."""
    disk_path = repo_root / entry.path

    if entry.kind == "gitlink":
        return entry.sha.encode("utf-8"), None

    # An index audit is bound to the indexed blob, so the recorded sha always
    # wins. A worktree copy replaced by a symlink -- or a tracked regular file
    # that now sits below a junction -- would otherwise substitute the link
    # target text for the staged bytes, letting a content scan clear benign
    # link text while the tree being published holds something else entirely.
    # For an index entry that genuinely *is* a symlink (mode 120000) the blob
    # content is the target text, so the same read is correct there too. The
    # worktree link is reported separately by the audit rather than by changing
    # which bytes are read.
    if entry.sha:
        try:
            res = subprocess.run(
                ["git", "cat-file", "-p", entry.sha],
                cwd=repo_root,
                env=isolated_git_env(root=repo_root),
                capture_output=True,
                check=False,
            )
            if res.returncode == 0:
                return res.stdout, None
            return None, f"git cat-file failed to read blob {entry.sha}"
        except Exception as exc:
            return None, f"failed to execute git cat-file: {exc}"

    # Fallback for untracked prospective files (sha is empty)
    if disk_path.is_file() and _filesystem_link_on_path(disk_path, repo_root) is None:
        try:
            return disk_path.read_bytes(), None
        except OSError as exc:
            return None, f"failed to read untracked file from disk: {exc}"

    return None, "file missing or unreadable"


def read_indexed_blobs_batch(
    entries: list[GitEntry],
    repo_root: Path = ROOT,
) -> dict[str, tuple[bytes | None, str | None]]:
    """Batch-read all exact Git index blobs in a single subprocess using git cat-file --batch."""
    result: dict[str, tuple[bytes | None, str | None]] = {}
    shas_to_query: list[tuple[str, str]] = []

    for entry in entries:
        disk_path = repo_root / entry.path
        if entry.kind == "gitlink":
            result[entry.path] = (entry.sha.encode("utf-8"), None)
            continue

        # See read_indexed_blob: the indexed blob is authoritative for an index
        # audit, whatever the worktree copy has since become.
        if entry.sha:
            shas_to_query.append((entry.path, entry.sha))
        else:
            if disk_path.is_file() and _filesystem_link_on_path(disk_path, repo_root) is None:
                try:
                    result[entry.path] = (disk_path.read_bytes(), None)
                except OSError as exc:
                    result[entry.path] = (None, f"failed to read untracked file from disk: {exc}")
            else:
                result[entry.path] = (None, "untracked file missing or unreadable")

    if not shas_to_query:
        return result

    try:
        proc = subprocess.Popen(
            ["git", "cat-file", "--batch"],
            cwd=repo_root,
            env=isolated_git_env(root=repo_root),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
        )
        assert proc.stdin and proc.stdout
        stdin_data = "".join(f"{sha}\n" for _, sha in shas_to_query).encode("utf-8")
        out_bytes, _ = proc.communicate(input=stdin_data)

        pos = 0
        out_len = len(out_bytes)
        for rel_path, expected_sha in shas_to_query:
            if pos >= out_len:
                result[rel_path] = (None, f"batch read ended unexpectedly for {expected_sha}")
                continue

            nl_idx = out_bytes.find(b"\n", pos)
            if nl_idx == -1:
                result[rel_path] = (None, f"invalid batch output header for {expected_sha}")
                break

            header = out_bytes[pos:nl_idx].decode("utf-8", errors="replace").strip()
            pos = nl_idx + 1

            if "missing" in header:
                result[rel_path] = (None, f"git blob missing: {expected_sha}")
                continue

            parts = header.split()
            if len(parts) >= 3 and parts[2].isdigit():
                size = int(parts[2])
                content = out_bytes[pos : pos + size]
                pos += size
                if pos < out_len and out_bytes[pos : pos + 1] == b"\n":
                    pos += 1
                result[rel_path] = (content, None)
            else:
                result[rel_path] = (None, f"malformed batch header '{header}' for {expected_sha}")
    except Exception:
        for rel_path, sha in shas_to_query:
            result[rel_path] = read_indexed_blob(GitEntry("100644", sha, "0", rel_path, "file"), repo_root)

    return result


def read_worktree_blobs(
    entries: list[GitEntry],
    repo_root: Path = ROOT,
) -> dict[str, tuple[bytes | None, str | None]]:
    """Read each entry's current working-tree bytes, falling back to its index blob.

    Content is taken from whatever is actually on disk, not from the index entry's
    recorded kind: an unstaged edit may have replaced a tracked symlink with a regular
    file, and the audit has to see the bytes that exist rather than the bytes Git last
    recorded.

    A path that is absent from the working tree is not a hiding place. Deleting a
    tracked file without committing the deletion still leaves its blob staged for
    publication, so those entries fall back to `git cat-file` instead of being skipped
    -- otherwise `rm` would silently clear a finding that a commit would reintroduce.
    """
    result: dict[str, tuple[bytes | None, str | None]] = {}
    fallback: list[GitEntry] = []

    for entry in entries:
        disk_path = repo_root / entry.path
        if entry.kind == "gitlink":
            result[entry.path] = (entry.sha.encode("utf-8"), None)
            continue
        link_path = _filesystem_link_on_path(disk_path, repo_root)
        if link_path is not None:
            # Same rule as read_candidate_file: a junction's target is an
            # absolute host path Git never stores, so it is not this entry's
            # content and must not become its audited bytes -- doing so records
            # that path's length and SHA-256 into the JSON and CSV output. A
            # real symlink's target text *is* the blob Git would publish, so it
            # stays readable and stays analysed.
            if _is_host_junction(link_path):
                result[entry.path] = (
                    None, "path lies on a host directory junction and was not followed")
                continue
            try:
                result[entry.path] = (str(link_path.readlink()).encode("utf-8"), None)
            except OSError as exc:
                result[entry.path] = (None, f"failed to read symlink target: {exc}")
            continue
        if disk_path.is_file():
            try:
                result[entry.path] = (disk_path.read_bytes(), None)
            except OSError as exc:
                result[entry.path] = (None, f"failed to read working-tree file from disk: {exc}")
            continue
        fallback.append(entry)

    if fallback:
        result.update(read_indexed_blobs_batch(fallback, repo_root))

    return result


def read_candidate_file(
    entry: GitEntry,
    candidate_root: Path,
) -> tuple[bytes | None, str | None]:
    """Read exact byte content of a candidate file from a materialized filesystem directory."""
    disk_path = candidate_root / entry.path

    if entry.kind == "symlink":
        link_path = _filesystem_link_on_path(disk_path, candidate_root)
        if link_path is None:
            return None, "candidate link entry is not a filesystem link"
        # A junction's target is an absolute host path that Git never stores,
        # so it is not the entry's content and must not become its bytes: it
        # would flow into hashes, content previews and finding details, and a
        # junction into a private directory would then print that path into
        # audit and CI logs. Refuse it generically. A real symlink's target text
        # *is* the blob Git would publish, so it is still returned and still
        # analysed for containment.
        if _is_host_junction(link_path):
            return None, "candidate link is a host directory junction and was not followed"
        try:
            target = link_path.readlink()
        except OSError as exc:
            return None, f"failed to read candidate symlink target: {exc}"
        return str(target).encode("utf-8"), None

    if disk_path.is_file():
        try:
            return disk_path.read_bytes(), None
        except OSError as exc:
            return None, f"failed to read candidate file from disk: {exc}"

    return None, "candidate file missing or unreadable"


def _decode_text_safe(data: bytes | None) -> str | None:
    if data is None:
        return None
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        return None


#: C0 control bytes other than tab, line feed and carriage return.
_NON_PRINTABLE_CONTROL_BYTES = bytes(byte for byte in range(32) if byte not in b"\t\n\r")


def _leak_scan_text(data: bytes) -> tuple[str, bool]:
    """A lossy text view of bytes the text checks do not read, for the leak scans only.

    A coloured console capture, BOM-less UTF-16 (Windows PowerShell redirection), Latin-1 text
    or a binary-suffixed dump is classed as binary or undecodable, yet it can hold a user path
    as plain characters. UTF-16 is decoded as UTF-16 (with a BOM, or when every second byte of
    its first 512 is NUL); anything else as UTF-8 with replacement characters, which keeps
    every ASCII run intact. The flag says whether the bytes are text in some encoding (UTF-16,
    or NUL-free valid UTF-8 that only the control-byte heuristic called binary) rather than
    opaque bytes: only text spells a key literal, and the literal parser is far too slow for
    megabytes of binary.
    """
    if data.startswith((b"\xff\xfe", b"\xfe\xff")):
        return data.decode("utf-16", errors="replace"), True
    head = data[:512]
    if len(head) >= 4:
        even, odd = head[0::2], head[1::2]
        if odd.count(0) == len(odd) and even.count(0) == 0:
            return data.decode("utf-16-le", errors="replace"), True
        if even.count(0) == len(even) and odd.count(0) == 0:
            return data.decode("utf-16-be", errors="replace"), True
    try:
        return data.decode("utf-8"), b"\x00" not in data
    except UnicodeDecodeError:
        return data.decode("utf-8", errors="replace"), False


def _is_binary_bytes(data: bytes) -> bool:
    if b"\x00" in data:
        return True
    try:
        decoded = data.decode("utf-8")
        if not decoded:
            return False
        # In valid UTF-8 a code point below 32 is that one byte, and no byte below
        # 0x80 occurs inside a multi-byte sequence, so counting the control bytes
        # counts the control characters exactly.
        non_printable = len(data) - len(data.translate(None, _NON_PRINTABLE_CONTROL_BYTES))
        return (non_printable / len(decoded)) > 0.05
    except UnicodeDecodeError:
        return True


def _forbidden_path(path: str) -> str | None:
    normalized = path
    while normalized.startswith("./"):
        normalized = normalized[2:]
    lower = normalized.lower()
    name = PurePosixPath(normalized).name
    if name.lower() == "functions.csv":
        return "local-only symbol reference"
    if any(lower.startswith(prefix.lower()) for prefix in FORBIDDEN_PREFIXES):
        return "private/generated path"
    if name == "reference_hashes.json":
        return "game-derived hash manifest"
    if (
        PurePosixPath(name).suffix.lower() in KEY_FILE_DATA_SUFFIXES
        and KEY_FILE_NAME.search(name)
    ):
        return "local-only key file"
    if name in ("vfpu_words.txt", "vfpu_words_local.txt", "nidseq_mine.txt", "pgd_keys.txt"):
        return "private/game-derived data artifact"
    if re.fullmatch(r"EBOOT\.BIN\.dec(?:\..+)?", name, re.IGNORECASE):
        return "raw decrypted/decompiler artifact"
    if re.search(r"(?:^|/)[^/]*_recomp(?:_\d+)?\.c$", normalized, re.IGNORECASE):
        return "generated recompiled source"
    if PurePosixPath(normalized).suffix.lower() in FORBIDDEN_EXTENSIONS:
        return f"prohibited extension {PurePosixPath(normalized).suffix}"
    return None


# Release-manifest dispositions that waive a binary finding (MAGIC, MAGIC_UNKNOWN, and for
# ``approved_binary`` the prohibited-extension PATH rule) for one path.
BINARY_WAIVER_DISPOSITIONS = ("approved_binary", "optional_excluded_if_unverified")
# The VFPU lookup tables: raw data with no magic, exempt from MAGIC_UNKNOWN by where they live.
VFPU_TABLE_PREFIX = "assets/vfpu/"


@dataclass(frozen=True)
class TrustedWaiverBase:
    """What a trusted base commit records about the audit's binary waivers.

    ``paths`` is every path of the base tree. ``declared`` is every path the base's publication
    profile includes, whether or not its tree carries the file. For a path the base's manifest
    waives, ``waivers`` holds ``(disposition, pinned SHA-256)``. ``blob_sha256`` is the SHA-256 of
    the base's own bytes at every path a waiver can cover: the ones its manifest waives and the
    ones under ``VFPU_TABLE_PREFIX``. The audited tree supplies none of it.
    """

    paths: frozenset[str]
    waivers: dict[str, tuple[str, str]]
    blob_sha256: dict[str, str]
    declared: frozenset[str]
    # The local hooks' base (#5111): the audit runs before the maintainer's admission, so a waiver
    # at a path new to the base holds only for a clean PNG under PENDING_BINARY_PREFIXES.
    before_admission: bool = False
    # Why the local hooks found no merge base (#5111), or empty when they did. With no base the
    # hooks cannot tell an approved binary from a re-pinned replacement, so no waiver holds.
    unavailable: str = ""
    # Git blob IDs for the same paths as blob_sha256, to check the index in a worktree audit.
    blob_ids: dict[str, str] = dataclass_field(default_factory=dict)
    # ``(path, SHA-256)`` of every binary the maintainer's trusted ledger admits (#6157), read by the
    # local hooks only. It speaks for a path new to the base and for nothing else.
    admitted: frozenset[tuple[str, str]] = frozenset()

    def holds(self, rel: str) -> bool:
        """Whether the base already has ``rel``: it carries the file, waives it or declares it."""
        return rel in self.paths or rel in self.waivers or rel in self.declared


def _manifest_pin(component: dict | None) -> str:
    hashes = (component or {}).get("hashes")
    pin = hashes.get("sha256") if isinstance(hashes, dict) else None
    return pin.lower() if isinstance(pin, str) else ""


def _binary_waiver_refusal(
    rel: str,
    disp: str,
    manifest_comp: dict | None,
    sha256: str,
    trusted_base: TrustedWaiverBase | None = None,
) -> tuple[str, str] | None:
    """Why the release manifest's binary waiver for ``rel`` does not cover the audited bytes.

    ``None`` when it does; otherwise the finding ``(code, detail)``. A waiver approves bytes, not
    a path: it holds only for the SHA-256 it pins, so different content under an approved name
    is reported like any other binary.

    Without a trusted base the pin is the audited manifest's own, which catches a file that
    changed without its pin. That manifest is part of the tree under audit, so it cannot vouch
    for a change to both. With a trusted base, a path the base already carries, that its
    manifest already waives or that its publication profile already declares is therefore held
    to the base: its manifest must record the same waiver, and the waiver holds when

    * the bytes are the ones the base vouches for and the pin is as the base has it (the change
      under audit did not touch the approval, whatever state the base is in); or
    * the bytes are the ones the base vouches for and the audited manifest pins exactly them.

    The base vouches for the file it carries. Its manifest's pin stands in only for a path it
    waives without carrying the file, so no pin the base holds approves other bytes at a path
    whose file the base has. A path the base's profile declares without carrying or waiving it
    has no bytes the base vouches for, so no waiver holds there. Any other path is new: its
    publication is the admission's decision, and the audited manifest's pin applies.

    ``disp`` comes from ``manifest_comp`` when there is one, else from the path's default
    disposition, and the findings say which.
    """
    pin = _manifest_pin(manifest_comp)
    actual = sha256.lower()
    waived_as = (
        f"the audited release manifest waives this path as {disp}"
        if manifest_comp
        else f"this path has no release-manifest component, and its default disposition {disp} is a waiver"
    )
    unpinned = (
        "APPROVED_BINARY_UNPINNED",
        f"{waived_as} without a hashes.sha256 pin; a waiver approves exact bytes",
    )
    if trusted_base is not None and trusted_base.holds(rel):
        base_waiver = trusted_base.waivers.get(rel)
        if base_waiver is None or base_waiver[0] != disp:
            return (
                "APPROVED_BINARY_UNPINNED",
                f"{waived_as}, but the trusted base does not record that waiver for it; the tree "
                "under audit cannot approve a binary at a path the base already carries, waives "
                "or declares",
            )
        base_pin = base_waiver[1]
        if rel in trusted_base.paths:
            vouched, source = trusted_base.blob_sha256.get(rel, ""), "the file the trusted base carries"
        else:
            vouched, source = base_pin, "the bytes the trusted base's release manifest pins"
        if actual and actual == vouched and pin == base_pin:
            return None
        if not pin:
            return unpinned
        if not actual or actual != vouched:
            return (
                "APPROVED_BINARY_CHANGED",
                f"bytes (sha256 {actual or 'unreadable'}) are not {source} (sha256 "
                f"{vouched or 'none'}); no pin approves other bytes at a path the base holds, "
                "and a replacement needs the maintainer's approval of the new bytes",
            )
        if pin != actual:
            return (
                "APPROVED_BINARY_CHANGED",
                f"the audited release manifest pins sha256 {pin} for this path, which is "
                f"not its bytes (sha256 {actual})",
            )
        return None
    if not pin:
        return unpinned
    if pin != actual:
        return (
            "APPROVED_BINARY_CHANGED",
            f"bytes (sha256 {actual or 'unreadable'}) are not the ones the release manifest pins "
            f"(sha256 {pin}); the waiver covers the pinned bytes only",
        )
    return None


# Before admission (#5111), a new binary is accepted only as a clean PNG in one of these folders,
# within these limits; any other new binary waits for the maintainer's admission.
PENDING_BINARY_PREFIXES = ("docs/media/", "docs/images/")
PENDING_PNG_MAX_BYTES = 8 * 1024 * 1024
PENDING_PNG_MAX_SIDE = 4096
# Bit depths each colour type allows, and its samples per pixel.
_PNG_COLOUR_TYPES = {0: ((1, 2, 4, 8, 16), 1), 2: ((8, 16), 3), 3: ((1, 2, 4, 8), 1),
                     4: ((8, 16), 2), 6: ((8, 16), 4)}
# The ancillary chunks a screenshot may carry, each with the one body size the PNG specification
# gives it for each colour type (absent: not allowed for that type), so no chunk has room for data
# the picture does not show. Text, EXIF, ICC profile and animation chunks, and every private chunk,
# can carry such data, so they are refused. tRNS for a palette image is sized by its PLTE instead.
_PENDING_PNG_ANCILLARY = {
    b"gAMA": {0: 4, 2: 4, 3: 4, 4: 4, 6: 4},
    b"cHRM": {0: 32, 2: 32, 3: 32, 4: 32, 6: 32},
    b"sRGB": {0: 1, 2: 1, 3: 1, 4: 1, 6: 1},
    b"pHYs": {0: 9, 2: 9, 3: 9, 4: 9, 6: 9},
    b"sBIT": {0: 1, 2: 3, 3: 3, 4: 2, 6: 4},
    b"bKGD": {0: 2, 2: 6, 3: 1, 4: 2, 6: 6},
    b"tRNS": {0: 2, 2: 6},
}
# Chunks the specification places before PLTE, and chunks it places after it.
_PNG_BEFORE_PLTE = frozenset({b"gAMA", b"cHRM", b"sRGB", b"sBIT"})
_PNG_AFTER_PLTE = frozenset({b"tRNS", b"bKGD"})


def _pending_png_chunk_refusal(kind: bytes, body: bytes, colour: int, depth: int,
                               palette: int) -> str | None:
    """Why one chunk before the image data does not fit a clean PNG; ``palette`` is PLTE's entries."""
    name = kind.decode("latin-1")
    if kind == b"PLTE":
        if colour not in (2, 3, 6):
            return f"PLTE is not allowed for colour type {colour}"
        limit = 1 << depth if colour == 3 else 256
        if not body or len(body) % 3 or len(body) // 3 > limit:
            return f"PLTE has {len(body)} bytes; it holds 1 to {limit} three-byte entries"
        return None
    if kind == b"tRNS" and colour == 3:
        if not palette:
            return "tRNS comes before PLTE"
        if not 0 < len(body) <= palette:
            return f"tRNS has {len(body)} bytes; the palette has {palette} entries"
        return None
    size = _PENDING_PNG_ANCILLARY.get(kind, {}).get(colour)
    if size is None:
        return f"chunk {name!r} is not allowed before admission"
    if len(body) != size:
        return f"chunk {name!r} has {len(body)} bytes; it has {size} for colour type {colour}"
    if kind == b"sRGB" and body[0] > 3:
        return "sRGB names no rendering intent"
    if kind == b"pHYs" and body[8] > 1:
        return "pHYs names no unit"
    if kind == b"sBIT" and not all(0 < bits <= (8 if colour == 3 else depth) for bits in body):
        return "sBIT names more bits than the image has"
    if kind == b"bKGD" and colour == 3 and body[0] >= palette:
        return "bKGD names no palette entry" if palette else "bKGD comes before PLTE"
    return None


def pending_binary_refusal(rel: str, data: bytes | None) -> str | None:
    """Why a binary at a path new to the base may not be pushed before admission (#5111).

    ``None`` for a clean PNG under ``PENDING_BINARY_PREFIXES``: a valid signature, every chunk's
    CRC right, ``IHDR`` first and valid, then at most one of each chunk the specification allows
    for its colour type at exactly the size it gives (``_PENDING_PNG_ANCILLARY``, ``PLTE`` and a
    palette image's ``tRNS`` bounded by the palette) in the specification's order, the image data
    one run of ``IDAT`` that inflates to exactly the rows ``IHDR`` describes, ``IEND`` right after
    it and nothing after that, at most ``PENDING_PNG_MAX_BYTES`` and ``PENDING_PNG_MAX_SIDE``
    pixels a side, not interlaced. Anything else is refused with the reason; the bytes are read,
    never decoded further.
    """
    if not rel.startswith(PENDING_BINARY_PREFIXES) or not rel.lower().endswith(".png"):
        return ("before the maintainer's admission, a new binary may be pushed only as a PNG under "
                + " or ".join(PENDING_BINARY_PREFIXES))
    if data is None:
        return "the file could not be read"
    if len(data) > PENDING_PNG_MAX_BYTES:
        return f"a PNG pushed before admission is at most {PENDING_PNG_MAX_BYTES} bytes; this is {len(data)}"
    if not data.startswith(b"\x89PNG\r\n\x1a\n"):
        return "not a PNG: the signature is missing"
    at = 8
    seen: list[bytes] = []
    idat = zlib.decompressobj()
    inflated = 0
    expected = 0
    colour = depth = palette = 0
    while True:
        if at + 12 > len(data):
            return "the PNG ends inside a chunk header, before IEND"
        length = struct.unpack(">I", data[at:at + 4])[0]
        kind = data[at + 4:at + 8]
        if length > len(data) - at - 12:
            return f"chunk {kind!r} runs past the end of the file"
        body = data[at + 8:at + 8 + length]
        crc = struct.unpack(">I", data[at + 8 + length:at + 12 + length])[0]
        if zlib.crc32(kind + body) & 0xFFFFFFFF != crc:
            return f"chunk {kind!r} has a wrong CRC"
        at += 12 + length
        if not seen and kind != b"IHDR":
            return "the first chunk is not IHDR"
        if kind == b"IHDR":
            if seen or length != 13:
                return "IHDR must come once, first, with 13 bytes"
            width, height, depth, colour, method, filt, interlace = struct.unpack(">IIBBBBB", body)
            allowed = _PNG_COLOUR_TYPES.get(colour)
            if not (0 < width <= PENDING_PNG_MAX_SIDE and 0 < height <= PENDING_PNG_MAX_SIDE):
                return f"the image is {width}x{height}; at most {PENDING_PNG_MAX_SIDE} pixels a side"
            if allowed is None or depth not in allowed[0] or method or filt or interlace:
                return "IHDR describes no image this check reads (bad depth, colour type, method or interlace)"
            expected = height * (1 + (width * depth * allowed[1] + 7) // 8)
        elif b"IDAT" in seen and kind not in (b"IDAT", b"IEND"):
            # Only more image data or the end may follow the image data, so the IDAT chunks are one
            # run and every other chunk comes before it.
            return f"chunk {kind.decode('latin-1')!r} comes after the image data"
        elif kind == b"IDAT":
            if colour == 3 and not palette:
                return "a palette image has no PLTE before its image data"
            # Inflate a bounded piece at a time and count, so a hostile stream cannot use memory.
            pending = body
            try:
                while pending and not idat.eof:
                    out = idat.decompress(pending, 65536)
                    inflated += len(out)
                    if inflated > expected:
                        return "the image data inflates to more than IHDR describes"
                    pending = idat.unconsumed_tail
            except zlib.error as error:
                return f"the image data is not a valid zlib stream ({error})"
            if idat.eof and (pending or idat.unused_data):
                return "the image data has bytes after its compressed stream"
        elif kind != b"IEND":
            if kind in seen:
                return f"chunk {kind.decode('latin-1')!r} comes twice"
            if palette and kind in _PNG_BEFORE_PLTE:
                return f"chunk {kind.decode('latin-1')!r} comes after PLTE"
            if kind == b"PLTE" and _PNG_AFTER_PLTE.intersection(seen):
                return "PLTE comes after tRNS or bKGD"
            refusal = _pending_png_chunk_refusal(kind, body, colour, depth, palette)
            if refusal is not None:
                return refusal
            if kind == b"PLTE":
                palette = length // 3
        seen.append(kind)
        if kind == b"IEND":
            break
    if length != 0:
        return "IEND carries data"
    if at != len(data):
        return f"{len(data) - at} byte(s) follow IEND"
    if b"IDAT" not in seen:
        return "the PNG has no image data"
    if not idat.eof or inflated != expected:
        return "the image data does not inflate to exactly the rows IHDR describes"
    return None


# Where the maintainer's detailed ledger is, for the local hooks (#6157). It is the variable that
# ``make provenance-refresh`` and ``make readiness`` already read.
TRUSTED_LEDGER_ENV = "NK_TRUSTED_LEDGER"
# The font endings under ``assets/fonts/ui``: the only high-risk endings an admission clears locally.
ADMITTED_FONT_SUFFIXES = (".ttf", ".otf")


def load_admitted_binaries(ledger: Path, repo_root: Path) -> frozenset[tuple[str, str]]:
    """``(path, SHA-256)`` of every binary that the maintainer's trusted ledger admits.

    A ledger record names paths and no bytes. The bytes of an admitted binary are in the V4 policy
    delta beside the ledger (``policy-deltas-v4/``), the document the hosted attestation asks for. An
    entry counts when it binds bytes and its claim is still the one the ledger makes for that path.
    Anything missing, unreadable or malformed raises ``RuntimeError``: a named ledger that cannot be
    used must not count as no ledger. The error names a file or folder without its private location.
    """
    import provenance_ledger  # noqa: PLC0415  (only the maintainer's local hooks need these two)
    import provenance_attest_verify as verifier  # noqa: PLC0415

    admitted: set[tuple[str, str]] = set()
    subject = "the ledger"
    try:
        # A ledger inside the audited tree would let the branch admit its own files.
        ledger = verifier._external_input(ledger, repo=repo_root, label="trusted ledger")
        records, _patterns, _ids = verifier.load_trusted_records(ledger.read_bytes())
        # iterdir, because glob hides a folder that cannot be read.
        folder = ledger.parent / PurePosixPath(provenance_ledger.POLICY_DELTA_V4_DIR).name
        if verifier._path_is_within(folder, repo_root):
            raise RuntimeError(f"{folder.name} leads into the repository under verification")
        for path in sorted(item for item in folder.iterdir() if item.suffix == ".json"):
            subject = f"the admission {path.name}"
            document = provenance_ledger._read_policy_delta_v4_document(path.read_bytes())
            selector = {**document, "include_added": [item["path"] for item in document["include_added"]]}
            key = hashlib.sha256(provenance_ledger.policy_delta_v3_bytes(selector)).hexdigest()
            if path.stem != key:
                raise RuntimeError(f"{subject} is not stored under the name of its content")
            for item in document["include_added"]:
                if item["binding"] != "bytes":
                    continue
                try:
                    claim = provenance_ledger.admission_claim(item["path"], records.get(item["path"]))
                except provenance_ledger.RefreshError:
                    continue  # the ledger no longer speaks for the path
                if claim == item["claim"]:
                    admitted.add((item["path"], item["sha256"]))
    except (verifier.VerifyError, provenance_ledger.RefreshError, ValueError) as error:
        raise RuntimeError(f"{subject}: {error}") from error
    except OSError as error:
        name = Path(error.filename).name if error.filename else subject
        raise RuntimeError(f"{name} cannot be read: {error.strerror or type(error).__name__}") from error
    return frozenset(admitted)


def _ledger_admits(entry: GitEntry, sha256: str, content_source: str, base: TrustedWaiverBase) -> bool:
    """Whether the trusted ledger admits exactly these bytes at this path new to ``base`` (#6157).

    Only for a regular file read from the index: a worktree audit reads bytes that may not be the ones
    a commit or a push carries. A high-risk name is never accepted here, except a font that is one only
    by its ending: the rest of its path is held to the same list.
    """
    from policy_sync import is_high_risk  # noqa: PLC0415  (only a named ledger needs it)

    name = entry.path
    for suffix in ADMITTED_FONT_SUFFIXES:
        if name.endswith(suffix):
            name = name[:-len(suffix)]
            break
    return (
        (entry.path, sha256) in base.admitted
        and not base.unavailable
        and content_source == CONTENT_INDEX
        and entry.mode in ("100644", "100755")
        and not is_high_risk(name)
    )


def _waives_extension_rule(reason: str, disp: str) -> bool:
    """Whether an ``approved_binary`` waiver, when it holds, covers this PATH finding.

    Project-authored build output (for example the profile-zero PSPDEV fixture) may carry a
    guest-executable suffix. Only that extension rule can be waived, and only by
    ``approved_binary``; ``_binary_waiver_refusal`` decides whether the waiver holds for the
    audited bytes, so a different file under an approved name is still reported. The
    private-path rules are never waived.
    """
    return reason.startswith("prohibited extension") and disp == "approved_binary"


def requires_byte_binding(rel: str, data: bytes | None, manifest_map: dict[str, dict]) -> bool:
    """Whether an admission of the new path ``rel`` must bind its bytes, not only its origin claim.

    For a path new to the trusted base the audit holds a waived file only to the pin the tree under
    audit records, and exempts a VFPU table by its path, so the admission is the only trusted
    decision about such bytes. That holds for a path the release manifest waives, any path under
    ``VFPU_TABLE_PREFIX`` (text included: the exemption is by path, so every new file there is
    byte-bound), and bytes the audit classes as binary.
    """
    return (
        (manifest_map.get(rel) or {}).get("disposition") in BINARY_WAIVER_DISPOSITIONS
        or rel.startswith(VFPU_TABLE_PREFIX)
        or (data is not None and (_is_binary_bytes(data) or _magic_kind(data, rel) is not None))
    )


def is_keystore_content(rel: str, text: str | None) -> bool:
    """True when the bytes look like a local-only KeyStore (issue #295).

    Every loadable KeyStore carries the format marker, so a tracked copy
    under any name would ship key material.  Source and prose files may
    name the format without carrying keys, so they stay exempt.
    """
    if not text or KEYSTORE_CONTENT_MARKER not in text:
        return False
    return PurePosixPath(rel).suffix.lower() not in KEYSTORE_MARKER_TEXT_EXEMPT


def _guest_header_kind(prefix: bytes) -> str | None:
    if prefix.startswith(b"\0PSF"):
        return "PSP PSF"
    if prefix.startswith(b"\0PBP"):
        return "PSP PBP"
    if prefix.startswith((b"~PSP", b"~SCE")):
        return "encrypted PSP module"
    if prefix.startswith(b"\x7fELF") and len(prefix) >= 20 and prefix[5] in (1, 2):
        byte_order: Literal["little", "big"] = "little" if prefix[5] == 1 else "big"
        if int.from_bytes(prefix[18:20], byte_order) == 8:  # EM_MIPS
            return "MIPS ELF"
    return None


def _magic_kind(data: bytes | None, path: str = "") -> str | None:
    if not data:
        return None
    guest = _guest_header_kind(data)
    if guest:
        return guest
    if data.startswith(b"\x7fELF"):
        return "ELF executable"
    if data.startswith(b"MZ"):
        return "PE executable"
    if data.startswith((b"PK\x03\x04", b"PK\x05\x06", b"PK\x07\x08")):
        return "ZIP archive"
    if data.startswith(b"SQLite format 3\0"):
        return "SQLite database"
    if data.startswith(b"\x03\x02\x23\x07") or data.startswith(b"\x07\x23\x02\x03"):
        return "SPIR-V shader bytecode"
    if data.startswith(b"\x89PNG\r\n\x1a\n"):
        return "PNG image"
    if data.startswith(b"\xff\xd8\xff"):
        return "JPEG image"
    if data.startswith(b"RIFF") and data[8:12] == b"WEBP":
        return "WebP image"
    if data.startswith(b"RIFF") and data[8:12] == b"WAVE":
        return "WAV audio"
    if data.startswith(b"OggS"):
        return "OGG audio"
    # PSP PGF fonts carry a 4-byte header size/offset field before the "PGF0"
    # signature, so the real layout is <4 bytes> "PGF0" -- e.g. the checked-in
    # replacement fonts begin b"\x00\x00\x88\x01PGF0". The previous checks
    # (startswith b"\x00PGF" / b"PGF") therefore never fired on an actual PGF
    # file, leaving this defence-in-depth layer blind to exactly the file type
    # under provenance review. Match the signature at its real offset, and keep
    # the offset-0 forms for any variant that omits the header word.
    if data[4:8] == b"PGF0" or data.startswith((b"PGF0", b"\x00PGF")):
        return "PSP PGF font"
    txt = _decode_text_safe(data)
    if txt and is_git_lfs_pointer(txt):
        return "Git LFS pointer"
    if len(data) >= 0x8006 and data[0x8001:0x8006] == b"CD001":
        return "ISO9660 image"
    return None


class ArtifactAuditError(ValueError):
    """The portable release archive or its independent reference failed validation."""


ARTIFACT_REFERENCE_FORMAT = "nakagawa-release-artifact-reference"
ARTIFACT_SUMS = "SHA256SUMS.txt"
#: The Windows ZIP holds its source tree and its build tools packed, so it is ready to use in seconds (#4266): two
#: ZIPs inside it, each with the folder its files unpack into. The player unpacks both once, when a build first needs
#: them, and checks every file against the list (package_builder_unpack_tools in src/player/package_builder.c).
ARTIFACT_PACKS = {"source.zip": "source/", "prereqs/build-tools.zip": "prereqs/"}
ARTIFACT_UNPACK_LIST = "prereqs/unpack-list.txt"
ARTIFACT_UNPACK_LIST_FORMAT = "nakagawa-unpack-list 1"
_ARTIFACT_SIGNING_RECORD = "signing-record.json"
_ARTIFACT_SIGNED_EXES = ("bin/nakagawa_player.exe", "bin/production_smoke.exe")
_ARTIFACT_RUNTIME_MANIFEST = "bin/runtime-manifest.json"
_ARTIFACT_SHOWCASE_IDS = frozenset(("TEST00007", "TEST00008"))
_ARTIFACT_ISOS = frozenset(f"bin/demos/images/{name}.iso" for name in _ARTIFACT_SHOWCASE_IDS)
_ARTIFACT_PREFIX_BYTES = 0x8006  # includes the ISO volume identifier
_ARTIFACT_REFERENCE_MAX_BYTES = 16 * 1024 * 1024
_ARTIFACT_SHA256 = re.compile(r"[0-9a-f]{64}")
_ARTIFACT_COMMIT = re.compile(r"[0-9a-f]{40}(?:[0-9a-f]{24})?")
_ARTIFACT_WINDOWS_DEVICES = re.compile(r"(?:con|prn|aux|nul|com[1-9¹²³]|lpt[1-9¹²³])(?:\.|$)", re.I)


@dataclass(frozen=True)
class ArtifactPin:
    role: str
    size: int
    sha256: str


@dataclass(frozen=True)
class ArtifactReference:
    source_commit: str
    files: dict[str, ArtifactPin]
    empty_folders: frozenset[str]
    signing_originals: dict[str, str | None] | None = None


@dataclass(frozen=True)
class ArtifactMember:
    path: str
    size: int
    open_bytes: Callable[[], IO[bytes]] | None


def _artifact_path(name: str, *, directory: bool = False) -> str:
    path = name.removesuffix("/") if directory else name
    parts = path.split("/")
    if (directory and name == path or
            any(not part or part in (".", "..") or part.lower() == ".git" or
                part.endswith((" ", ".")) or _ARTIFACT_WINDOWS_DEVICES.match(part) for part in parts) or
            re.search(r'[\x00-\x1f\x7f\\:<>"|?*]', path)):
        raise ArtifactAuditError(f"ARTIFACT_MEMBER_PATH: {name!r}")
    return path


def _artifact_role(path: str) -> str:
    if path.startswith("bin/demos/"):
        return "showcase"
    if path.startswith("bin/"):
        return "runtime"
    if path.startswith("prereqs/"):
        return "prerequisite"
    if path.startswith("source/"):
        return "source"
    return "distribution"


def _artifact_guest_kind(prefix: bytes) -> str | None:
    # A disc marker must not hide another format at the start of a showcase image.
    if prefix[0x8001:0x8006] == b"CD001":
        return _magic_kind(prefix)
    return _guest_header_kind(prefix)


def _artifact_is_pe(prefix: bytes) -> bool:
    if not prefix.startswith(b"MZ") or len(prefix) < 64:
        return False
    offset = int.from_bytes(prefix[60:64], "little")
    return offset >= 64 and prefix[offset:offset + 4] == b"PE\0\0"


def _artifact_check_kind(path: str, prefix: bytes) -> None:
    guest = _artifact_guest_kind(prefix)
    if path in _ARTIFACT_ISOS and guest != "ISO9660 image":
        raise ArtifactAuditError(f"ARTIFACT_MEMBER_FORMAT: {path} is not an ISO9660 image")
    if guest and (guest != "ISO9660 image" or path not in _ARTIFACT_ISOS):
        raise ArtifactAuditError(f"ARTIFACT_GUEST_CONTENT: {path} contains {guest}")
    if _artifact_is_pe(prefix):
        parts = path.split("/")
        player = len(parts) == 2 and parts[0] == "bin"
        showcase = (len(parts) >= 5 and parts[:3] == ["bin", "demos", "packages"] and
                    parts[3] in _ARTIFACT_SHOWCASE_IDS)
        toolchain = path.startswith(("prereqs/python/", "prereqs/msys64/ucrt64/"))
        if not (player or showcase or toolchain):
            raise ArtifactAuditError(f"ARTIFACT_BINARY_ROLE: unexpected PE location {path}")


def _artifact_directory_members(root: Path) -> Iterable[ArtifactMember]:
    pending = [root]
    while pending:
        folder = pending.pop()
        with os.scandir(folder) as children:
            entries = sorted(children, key=lambda child: child.name)
        if not entries and folder != root:
            yield ArtifactMember(folder.relative_to(root).as_posix() + "/", 0, None)
        for child in entries:
            path = Path(child.path)
            name = path.relative_to(root).as_posix()
            _artifact_path(name)
            if child.is_symlink() or path.is_junction():
                raise ArtifactAuditError(f"ARTIFACT_MEMBER_TYPE: {name} is a link")
            if child.is_dir(follow_symlinks=False):
                pending.append(path)
            elif child.is_file(follow_symlinks=False):
                open_binary: Callable[[Literal["rb"]], IO[bytes]] = path.open
                yield ArtifactMember(name, child.stat(follow_symlinks=False).st_size, partial(open_binary, "rb"))
            else:
                raise ArtifactAuditError(f"ARTIFACT_MEMBER_TYPE: {name} is not a regular file")


def _artifact_zip_members(archive: zipfile.ZipFile) -> Iterable[ArtifactMember]:
    for info in archive.infolist():
        name = info.orig_filename
        directory = info.is_dir()
        _artifact_path(name, directory=directory)
        expected_mode = stat.S_IFDIR if directory else stat.S_IFREG
        if stat.S_IFMT(info.external_attr >> 16) not in (0, expected_mode) or (directory and info.file_size):
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_TYPE: {name}")
        if info.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED) or info.flag_bits & 1:
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_ENCODING: {name}")
        if directory:
            with archive.open(info):
                pass
        yield ArtifactMember(name, info.file_size, None if directory else partial(archive.open, info))


#: The Linux release archive (#306): gzip's magic, the archive suffix and the only member types it holds.
_ARTIFACT_GZIP_MAGIC = b"\x1f\x8b"
_ARTIFACT_TAR_SUFFIX = ".tar.gz"
_ARTIFACT_TAR_TYPES = frozenset((tarfile.REGTYPE, tarfile.AREGTYPE, tarfile.DIRTYPE))
#: The modes stage_install.write_portable_tar gives: 0755 for every folder and for a file with an
#: execute bit in the stage, 0644 for every other file.
_ARTIFACT_TAR_FOLDER_MODES = frozenset((0o755,))
_ARTIFACT_TAR_FILE_MODES = frozenset((0o644, 0o755))
#: Programs the Linux archive carries at 0755, so the unpacked folder starts as it is.
_ARTIFACT_TAR_PROGRAMS = frozenset(("bin/nakagawa_player",))
#: How much compressed input the gzip check reads, and how much it inflates, at a time.
_ARTIFACT_GZIP_CHUNK = 1 << 20


def _artifact_tar_root(path: Path) -> str:
    """The one top-level folder of ``<name>.tar.gz``: ``<name>``."""
    name = path.name
    if not name.endswith(_ARTIFACT_TAR_SUFFIX) or name == _ARTIFACT_TAR_SUFFIX:
        raise ArtifactAuditError(f"ARTIFACT_TAR_NAME: {name!r} does not end in {_ARTIFACT_TAR_SUFFIX}")
    return name.removesuffix(_ARTIFACT_TAR_SUFFIX)


def _artifact_tar_open(archive: tarfile.TarFile, info: tarfile.TarInfo) -> IO[bytes]:
    stream = archive.extractfile(info)
    if stream is None:
        raise ArtifactAuditError(f"ARTIFACT_MEMBER_TYPE: {info.name!r} has no file data")
    return stream


def _artifact_tar_members(archive: tarfile.TarFile, root: str) -> Iterable[ArtifactMember]:
    """The members under ``root/``, named without it; a folder only when it holds nothing.

    The names are the resolved ones (PAX and GNU long names applied). Anything but a
    regular file or a folder, a sparse or set-id member, a mode the writer does not give
    (a folder not at 0755, a file not at 0644 or 0755, a program in
    ``_ARTIFACT_TAR_PROGRAMS`` not at 0755), a name outside ``root/``, a repeated name, and
    an archive without its ``root`` folder are refused.
    """
    _artifact_path(root)
    prefix = root + "/"
    names: set[str] = set()
    members: list[tuple[str, tarfile.TarInfo]] = []
    parents: set[str] = set()
    root_seen = False
    for info in archive.getmembers():
        name = info.name
        if info.type not in _ARTIFACT_TAR_TYPES or info.sparse is not None:
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_TYPE: {name!r} is not a regular file or folder")
        if info.mode & 0o7000:
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_MODE: {name!r} has a set-id or sticky bit")
        if name in names:
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_DUPLICATE: {name!r}")
        names.add(name)
        permissions = info.mode & 0o777
        if permissions not in (_ARTIFACT_TAR_FOLDER_MODES if info.isdir() else _ARTIFACT_TAR_FILE_MODES):
            allowed = "a folder must be 0755" if info.isdir() else "a file must be 0644 or 0755"
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_MODE: {name!r} has mode {permissions:04o}; {allowed}")
        if name == root:
            if not info.isdir():
                raise ArtifactAuditError(f"ARTIFACT_MEMBER_TYPE: the top-level {root!r} is not a folder")
            root_seen = True
            continue
        if not name.startswith(prefix):
            raise ArtifactAuditError(f"ARTIFACT_TAR_OUTSIDE_ROOT: {name!r} is not under {prefix}")
        relative = _artifact_path(name.removeprefix(prefix))
        if relative in _ARTIFACT_TAR_PROGRAMS and permissions != 0o755:
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_MODE: {relative} is a program and must be 0755, "
                                     f"not {permissions:04o}")
        members.append((relative, info))
        if "/" in relative:
            parents.add(relative.rsplit("/", 1)[0])
    if not root_seen:
        raise ArtifactAuditError(f"ARTIFACT_TAR_ROOT_MISSING: no {prefix} folder entry")
    for relative, info in members:
        if info.isdir():
            if relative not in parents:
                yield ArtifactMember(relative + "/", 0, None)
        else:
            yield ArtifactMember(relative, info.size, partial(_artifact_tar_open, archive, info))


def _artifact_is_gzip(path: Path) -> bool:
    with path.open("rb") as stream:
        return stream.read(len(_ARTIFACT_GZIP_MAGIC)) == _ARTIFACT_GZIP_MAGIC


def _artifact_gzip_check(path: Path) -> None:
    """Inflate the whole gzip stream, so its CRC-32 and length trailer are checked.

    The tar reader stops at the archive's end marker and never reaches the trailer. The
    writer emits one gzip member and nothing after it, so a stream that ends early, a
    second member and any other trailing byte are refused too.
    """
    inflate = zlib.decompressobj(16 + zlib.MAX_WBITS)
    try:
        with path.open("rb") as stream:
            while not inflate.eof and (chunk := stream.read(_ARTIFACT_GZIP_CHUNK)):
                while chunk and not inflate.eof:
                    inflate.decompress(chunk, _ARTIFACT_GZIP_CHUNK)
                    chunk = inflate.unconsumed_tail
            trailing = bool(inflate.unused_data or stream.read(1))
    except zlib.error as exc:
        raise ArtifactAuditError(f"ARTIFACT_TAR_GZIP: {exc}") from exc
    if not inflate.eof:
        raise ArtifactAuditError("ARTIFACT_TAR_GZIP: the gzip stream ends before its CRC-32 and length trailer")
    if trailing:
        raise ArtifactAuditError("ARTIFACT_TAR_GZIP: data follows the archive's one gzip stream")


def _artifact_record_name(name: str, directory: bool, seen: dict[str, tuple[str, bool]],
                          explicit: set[str]) -> str:
    path = _artifact_path(name, directory=directory)
    if path in explicit:
        raise ArtifactAuditError(f"ARTIFACT_MEMBER_DUPLICATE: {path}")
    explicit.add(path)
    parts = path.split("/")
    for count in range(1, len(parts) + 1):
        prefix = "/".join(parts[:count])
        entry = (prefix, count < len(parts) or directory)
        if seen.setdefault(prefix.casefold(), entry) != entry:
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_COLLISION: {path}")
    return path


def _artifact_read_pin(member: ArtifactMember) -> tuple[ArtifactPin, bytes]:
    assert member.open_bytes is not None
    with member.open_bytes() as stream:
        prefix = stream.read(min(member.size, _ARTIFACT_PREFIX_BYTES))
        digest = hashlib.sha256(prefix)
        remaining = member.size - len(prefix)
        while remaining:
            block = stream.read(min(remaining, 1024 * 1024))
            if not block:
                raise ArtifactAuditError(f"ARTIFACT_MEMBER_SIZE: {member.path} ended early")
            digest.update(block)
            remaining -= len(block)
        if stream.read(1):
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_SIZE: {member.path} grew during the audit")
    return ArtifactPin(_artifact_role(member.path), member.size, digest.hexdigest()), prefix


def require_separate_artifact_paths(first: Path, second: Path) -> None:
    """Keep the archive and all verification inputs outside one another."""
    try:
        first, second = first.resolve(), second.resolve()
    except (OSError, RuntimeError) as exc:
        raise ArtifactAuditError(f"ARTIFACT_REFERENCE_PATH: {exc}") from exc
    if first.is_relative_to(second) or second.is_relative_to(first):
        raise ArtifactAuditError("ARTIFACT_REFERENCE_NOT_SEPARATE: candidate and reference paths overlap")


def _artifact_load_json(path: Path):
    with path.open("rb") as stream:
        data = stream.read(_ARTIFACT_REFERENCE_MAX_BYTES + 1)
    if len(data) > _ARTIFACT_REFERENCE_MAX_BYTES:
        raise ArtifactAuditError("ARTIFACT_REFERENCE_INVALID: reference metadata is too large")
    try:
        return json.loads(data)
    except ValueError as exc:
        raise ArtifactAuditError("ARTIFACT_REFERENCE_INVALID: expected JSON metadata") from exc


def _artifact_reference_file(path: Path) -> ArtifactReference:
    record = _artifact_load_json(path)
    if (not isinstance(record, dict) or record.get("format") != ARTIFACT_REFERENCE_FORMAT or
            type(record.get("schema_version")) is not int or record["schema_version"] != 1 or
            not isinstance(record.get("files"), list) or not isinstance(record.get("empty_folders"), list)):
        raise ArtifactAuditError("ARTIFACT_REFERENCE_INVALID: expected a version 1 release reference")
    seen: dict[str, tuple[str, bool]] = {}
    explicit: set[str] = set()
    files: dict[str, ArtifactPin] = {}
    for row in record["files"]:
        if not isinstance(row, dict) or not isinstance(row.get("path"), str):
            raise ArtifactAuditError("ARTIFACT_REFERENCE_INVALID: expected a member pin")
        name = _artifact_record_name(row["path"], False, seen, explicit)
        size, digest, role = row.get("size"), row.get("sha256"), row.get("role")
        if (name == ARTIFACT_SUMS or type(size) is not int or size < 0 or
                not isinstance(digest, str) or not _ARTIFACT_SHA256.fullmatch(digest) or role != _artifact_role(name)):
            raise ArtifactAuditError(f"ARTIFACT_REFERENCE_INVALID: invalid pin for {name}")
        files[name] = ArtifactPin(role, size, digest)
    directories = set()
    for name in record["empty_folders"]:
        if not isinstance(name, str):
            raise ArtifactAuditError("ARTIFACT_REFERENCE_INVALID: expected an empty folder path")
        _artifact_record_name(name, True, seen, explicit)
        directories.add(name)
    return _artifact_reference(record.get("source_commit"), files, directories)


def _artifact_reference(commit: object, files: dict[str, ArtifactPin], directories: set[str],
                        signing_originals: dict[str, str | None] | None = None) -> ArtifactReference:
    if not isinstance(commit, str) or not _ARTIFACT_COMMIT.fullmatch(commit) or "toolchain.json" not in files:
        raise ArtifactAuditError("ARTIFACT_REFERENCE_INVALID: expected frozen source identity and toolchain pin")
    # The writer produces this file from the same sorted member names. Derive its
    # expected bytes from the independent pins, never from the candidate's list.
    files[ARTIFACT_SUMS] = artifact_pin(ARTIFACT_SUMS, artifact_sums(files))
    return ArtifactReference(commit, files, frozenset(directories), signing_originals)


def artifact_pin(path: str, data: bytes) -> ArtifactPin:
    return ArtifactPin(_artifact_role(path), len(data), hashlib.sha256(data).hexdigest())


def _artifact_ordinal(files: Mapping[str, ArtifactPin]) -> list[tuple[str, ArtifactPin]]:
    return sorted(files.items(), key=lambda item: item[0].encode("utf-8"))


def artifact_sums(files: Mapping[str, ArtifactPin]) -> bytes:
    """``SHA256SUMS.txt`` over ``files``, in ordinal path order."""
    return "".join(f"{pin.sha256}  {name}\n" for name, pin in _artifact_ordinal(files)).encode("utf-8")


def artifact_unpack_list(files: Mapping[str, ArtifactPin], build_identity: Sequence[str]) -> bytes:
    """The unpack list of a packed ZIP: a head line with the source tree's build identity, then every file of the
    whole ``source/`` and ``prereqs/`` as ``<sha256> <size> <path>``, in ordinal path order.

    ``files`` pins the whole layout. The few files its ``bin/assets`` holds for ``source/assets`` too
    (``stage_install.py --assets-once``) are listed at their place in ``source/``, so the unpacked tree is complete.
    """
    listed = {name: pin for name, pin in files.items() if name.startswith(tuple(ARTIFACT_PACKS.values()))}
    for name, pin in files.items():
        if name.startswith("bin/assets/"):
            listed.setdefault("source/" + name.removeprefix("bin/"), pin)
    lines = [f"{ARTIFACT_UNPACK_LIST_FORMAT} {' '.join(build_identity)}\n"]
    lines += [f"{pin.sha256} {pin.size} {name}\n" for name, pin in _artifact_ordinal(listed)]
    return "".join(lines).encode("utf-8")


def _artifact_check_approved(path: str, actual: ArtifactPin, approved: Path | None) -> None:
    if approved is None or approved.is_symlink() or not approved.is_file():
        raise ArtifactAuditError(f"ARTIFACT_REFERENCE_ROLE_UNBOUND: {path}")
    if approved.stat().st_size != actual.size:
        raise ArtifactAuditError(f"ARTIFACT_REFERENCE_ROLE_MISMATCH: {path}")
    with approved.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    if digest != actual.sha256:
        raise ArtifactAuditError(f"ARTIFACT_REFERENCE_ROLE_MISMATCH: {path}")


def _artifact_signing_originals(attested_bundle: Path, toolchain_pin: ArtifactPin) -> dict[str, str | None]:
    """Pin the signed files back to the separately verified, pre-sign bundle."""
    _artifact_check_approved("toolchain.json", toolchain_pin, attested_bundle / "toolchain.json")
    attested_bin = attested_bundle / "bin"
    if attested_bin.is_symlink() or attested_bin.is_junction() or not attested_bin.is_dir():
        raise ArtifactAuditError("ARTIFACT_SIGNING_ORIGINALS: the attested bin/ is not a plain folder")
    hashes: dict[str, str | None] = {}
    for name in (*_ARTIFACT_SIGNED_EXES, _ARTIFACT_RUNTIME_MANIFEST):
        original = attested_bundle / name
        try:
            mode = original.lstat().st_mode
        except FileNotFoundError:
            if name == _ARTIFACT_RUNTIME_MANIFEST:
                hashes[name] = None
                continue
            raise ArtifactAuditError(f"ARTIFACT_SIGNING_ORIGINALS: missing {name}") from None
        if not stat.S_ISREG(mode):
            raise ArtifactAuditError(f"ARTIFACT_SIGNING_ORIGINALS: {name} is not a plain file")
        with original.open("rb") as stream:
            hashes[name] = hashlib.file_digest(stream, "sha256").hexdigest()
    return hashes


def _artifact_reference_directory(path: Path, approved_bundle: Path | None,
                                  approved_prereqs: Path | None, attested_bundle: Path | None) -> ArtifactReference:
    for approved in (approved_bundle, approved_prereqs, attested_bundle):
        if approved is not None:
            require_separate_artifact_paths(path, approved)
    seen: dict[str, tuple[str, bool]] = {}
    explicit: set[str] = set()
    files: dict[str, ArtifactPin] = {}
    directories: set[str] = set()
    for member in _artifact_directory_members(path):
        _artifact_record_name(member.path, member.open_bytes is None, seen, explicit)
        if member.open_bytes is None:
            directories.add(member.path)
        elif member.path != ARTIFACT_SUMS:
            pin, prefix = _artifact_read_pin(member)
            _artifact_check_kind(member.path, prefix)
            if pin.role == "prerequisite":
                approved = approved_prereqs / member.path.removeprefix("prereqs/") if approved_prereqs else None
                _artifact_check_approved(member.path, pin, approved)
            elif pin.role in ("runtime", "showcase"):
                approved = approved_bundle / member.path if approved_bundle else None
                # An older attested bundle can lack this derived runtime inventory.
                # The portable writer verifies it against the independently bound bin/ files.
                locally_generated_manifest = (member.path == "bin/runtime-manifest.json" and
                                              approved is not None and not approved.exists())
                if not locally_generated_manifest:
                    _artifact_check_approved(member.path, pin, approved)
            files[member.path] = pin
    approved_bin = approved_bundle / "bin" if approved_bundle is not None else None
    for path_prefix, approved in (("bin/", approved_bin), ("prereqs/", approved_prereqs)):
        if approved is None:
            continue
        for member in _artifact_directory_members(approved):
            expected = path_prefix + member.path
            if expected not in (directories if member.open_bytes is None else files):
                raise ArtifactAuditError(f"ARTIFACT_REFERENCE_ROLE_MISSING: {expected}")
    if approved_bundle is not None and "toolchain.json" in files:
        _artifact_check_approved("toolchain.json", files["toolchain.json"], approved_bundle / "toolchain.json")
    approved_record = approved_bundle / _ARTIFACT_SIGNING_RECORD if approved_bundle is not None else None
    recorded = files.get(_ARTIFACT_SIGNING_RECORD)
    if recorded is not None:
        _artifact_check_approved(_ARTIFACT_SIGNING_RECORD, recorded, approved_record)
    elif approved_record is not None and (approved_record.exists() or approved_record.is_symlink()):
        raise ArtifactAuditError(f"ARTIFACT_REFERENCE_ROLE_MISSING: {_ARTIFACT_SIGNING_RECORD}")
    signing_originals = None
    if attested_bundle is not None:
        if recorded is None or approved_bundle is None or "toolchain.json" not in files:
            raise ArtifactAuditError("ARTIFACT_SIGNING_ORIGINALS: expected a signed layout and its toolchain pin")
        require_separate_artifact_paths(attested_bundle, approved_bundle)
        signing_originals = _artifact_signing_originals(attested_bundle, files["toolchain.json"])
    return _artifact_reference(_artifact_toolchain_commit(_artifact_load_json(path / "toolchain.json")),
                               files, directories, signing_originals)


def _artifact_toolchain_commit(toolchain: object) -> object:
    candidate = toolchain.get("candidate") if isinstance(toolchain, dict) else None
    return candidate.get("commit") if isinstance(candidate, dict) else None


def load_artifact_reference(path: Path, *, approved_bundle: Path | None = None,
                            approved_prereqs: Path | None = None,
                            attested_bundle: Path | None = None) -> ArtifactReference:
    """Read a separately approved pin map, or pin an independent reference layout.

    The latter verifies package executable/image and prerequisite members against
    their separately verified build bundle and reconstructed prerequisite tree.
    For signed bundles, the release orchestrator also verifies and supplies
    the unchanged pre-sign bundle to bind the signing record to its originals.
    """
    try:
        if path.is_dir():
            return _artifact_reference_directory(path, approved_bundle, approved_prereqs, attested_bundle)
        if any(item is not None for item in (approved_bundle, approved_prereqs, attested_bundle)):
            raise ArtifactAuditError("ARTIFACT_REFERENCE_INVALID: approved input directories require a layout reference")
        return _artifact_reference_file(path)
    except OSError as exc:
        raise ArtifactAuditError(f"ARTIFACT_REFERENCE_UNREADABLE: {exc}") from exc


def _artifact_check_signing_record(data: bytes, reference: ArtifactReference) -> None:
    # These are SHA-256 relationships from the already approved derivative record.
    # SignTool verifies Authenticode when the release owner produces that record.
    try:
        record = json.loads(data)
    except ValueError as exc:
        raise ArtifactAuditError("ARTIFACT_SIGNING_RECORD_INVALID: unreadable JSON") from exc
    if (not isinstance(record, dict) or record.get("format") != "nakagawa-signing-record" or
            type(record.get("schema")) is not int or record["schema"] != 1 or record.get("digest_algorithm") != "sha256"):
        raise ArtifactAuditError("ARTIFACT_SIGNING_RECORD_INVALID: expected the version 1 SHA-256 signing record")
    groups = (
        ("files", "unsigned_sha256", "signed_sha256", set(_ARTIFACT_SIGNED_EXES)),
        ("refreshed_files", "attested_sha256", "refreshed_sha256", {_ARTIFACT_RUNTIME_MANIFEST}),
    )
    for group, original_field, final_field, remaining in groups:
        rows = record.get(group)
        if not isinstance(rows, list) or len(rows) != len(remaining):
            raise ArtifactAuditError(f"ARTIFACT_SIGNING_RECORD_INVALID: incomplete {group}")
        for row in rows:
            path = row.get("path") if isinstance(row, dict) else None
            if not isinstance(path, str) or path not in remaining:
                raise ArtifactAuditError(f"ARTIFACT_SIGNING_RECORD_INVALID: unexpected path in {group}")
            remaining.remove(path)
            original = row.get(original_field)
            originals = reference.signing_originals
            absent_inventory = (path == _ARTIFACT_RUNTIME_MANIFEST and original_field in row and
                                original is None and originals is not None and originals[path] is None)
            if not absent_inventory and (not isinstance(original, str) or not _ARTIFACT_SHA256.fullmatch(original)):
                raise ArtifactAuditError(f"ARTIFACT_SIGNING_RECORD_INVALID: invalid {original_field} for {path}")
            if originals is not None and original != originals[path]:
                raise ArtifactAuditError(f"ARTIFACT_SIGNING_RECORD_ORIGINAL_DIGEST: {path}")
            pin = reference.files.get(path)
            if pin is None or pin.sha256 != row.get(final_field):
                raise ArtifactAuditError(f"ARTIFACT_SIGNING_RECORD_DIGEST: {path}")


def _audit_artifact_members(members: Iterable[ArtifactMember], reference: ArtifactReference) -> None:
    seen: dict[str, tuple[str, bool]] = {}
    explicit: set[str] = set()
    files = []
    for member in members:
        directory = member.open_bytes is None
        _artifact_record_name(member.path, directory, seen, explicit)
        expected = reference.empty_folders if directory else reference.files
        if member.path not in expected:
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_UNEXPECTED: {member.path}")
        if not directory:
            files.append(member)
    missing = (reference.files.keys() | {name.rstrip("/") for name in reference.empty_folders}) - explicit
    if missing:
        raise ArtifactAuditError(f"ARTIFACT_MEMBER_MISSING: {min(missing)}")
    for member in files:
        pin = reference.files[member.path]
        if pin.size != member.size:
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_SIZE: {member.path}")
        actual, prefix = _artifact_read_pin(member)
        _artifact_check_kind(member.path, prefix)
        if actual != pin:
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_DIGEST: {member.path}")
        if member.path == _ARTIFACT_SIGNING_RECORD:
            _artifact_check_signing_record(prefix, reference)
        elif member.path == "toolchain.json":
            try:
                assert member.open_bytes is not None
                with member.open_bytes() as stream:
                    commit = _artifact_toolchain_commit(json.loads(stream.read()))
            except ValueError as exc:
                raise ArtifactAuditError("ARTIFACT_TOOLCHAIN_INVALID: unreadable source identity") from exc
            if commit != reference.source_commit:
                raise ArtifactAuditError("ARTIFACT_TOOLCHAIN_COMMIT: source identity differs from reference")


def _artifact_build_identity(members: Iterable[ArtifactMember]) -> tuple[str, ...]:
    """The build identity of the source tree in ``members``, computed from a copy of its files."""
    from nk_core import package_cache  # noqa: PLC0415 - only a packed ZIP needs it

    with tempfile.TemporaryDirectory(prefix="nakagawa-audit-source-") as folder:
        for member in members:
            if member.open_bytes is not None and member.path.startswith("source/"):
                copy = Path(folder, member.path)
                copy.parent.mkdir(parents=True, exist_ok=True)
                with member.open_bytes() as stream, copy.open("xb") as output:
                    shutil.copyfileobj(stream, output)
        identity: tuple[str, ...] = package_cache.source_build_identity(Path(folder, "source"))
        return identity


#: The attributes in a directory record of the release ZIP and of the archives in it (stage_install._zip_info).
_ARTIFACT_ZIP_FILE = (stat.S_IFREG | 0o644) << 16
_ARTIFACT_ZIP_FOLDER = (stat.S_IFDIR | 0o755) << 16 | 0x10


def _artifact_check_zip_bytes(name: str, data: bytes, archive: zipfile.ZipFile) -> None:
    """Refuse a ZIP that holds anything but its entries: no byte of it may go unread (#4266).

    ``data`` must be, without a gap, each entry's local header, name and packed bytes, then each entry's directory
    record and name, then the end record, all in the one form the release packer writes. So it has no extra field, no
    comment, nothing before, between or after these and one date for every entry, each packed stream ends where its
    entry does, and an entry's two headers agree (the launcher unpacks no archive where they don't).
    """
    def refuse(problem: str) -> NoReturn:
        raise ArtifactAuditError(f"ARTIFACT_ZIP_BYTES: {name} {problem}")

    if archive.comment:
        refuse("has an archive comment")
    position = 0
    records: list[tuple[str, bytes]] = []
    for info in archive.infolist():
        entry = info.orig_filename
        length = len(entry.encode("utf-8" if info.flag_bits & 0x800 else "cp437"))
        if info.comment:
            refuse(f"gives {entry} a comment")
        if info.header_offset != position:
            refuse(f"holds other bytes before {entry}")
        header = data[position:position + 30]
        # The local header ends with the lengths of its name and of its extra field.
        if info.extra or header[26:] != struct.pack("<HH", length, 0):
            refuse(f"gives {entry} an extra field")
        # Version 2.0, no flag but the one for a name that isn't ASCII, and the date of the first entry.
        flag = 0 if entry.isascii() else 0x800
        if header[:8] != struct.pack("<4s2H", b"PK\3\4", 20, flag) or header[10:14] != data[10:14]:
            refuse(f"gives {entry} a header the packer does not write")
        start = position + 30 + length
        records.append((entry, struct.pack("<4s2B", b"PK\1\2", 20, 3) + header[4:] + struct.pack(
            "<3H2L", 0, 0, 0, _ARTIFACT_ZIP_FOLDER if info.is_dir() else _ARTIFACT_ZIP_FILE, position) +
            data[position + 30:start]))
        position = start + info.compress_size
        packed = data[start:position]
        if info.compress_type == zipfile.ZIP_STORED:
            whole = info.compress_size == info.file_size
        else:
            inflate = zlib.decompressobj(-zlib.MAX_WBITS)
            unpacked = len(inflate.decompress(packed, info.file_size + 1))
            whole = unpacked == info.file_size and inflate.eof and not inflate.unused_data
        if not whole:
            refuse(f"holds other bytes in the packed data of {entry}")
    end = position + sum(len(record) for _, record in records)
    if len(data) != end + 22:
        refuse("holds other bytes after its entries")
    at = position
    for entry, record in records:
        if data[at:at + len(record)] != record:
            refuse(f"gives {entry} a directory record that does not fit it")
        at += len(record)
    if data[end:] != struct.pack("<4s4H2LH", b"PK\5\6", 0, 0, len(records), len(records), end - position, position, 0):
        refuse("has an end record that does not fit it")


def _audit_packed_members(members: Iterable[ArtifactMember], reference: ArtifactReference) -> None:
    """Audit a package that holds its source tree and build tools packed (#4266).

    Every file inside the two archives passes the checks it would pass at the place it unpacks to, so the package
    holds each file of the reference exactly once. The reference pins the whole layout; the unpack list and the
    package's own ``SHA256SUMS.txt`` must be exactly what those pins and the two archives give.
    """
    own: dict[str, bytes] = {}
    outside: list[ArtifactMember] = []
    inside: list[ArtifactMember] = []
    for member in members:
        if (member.path in (*ARTIFACT_PACKS, ARTIFACT_UNPACK_LIST, ARTIFACT_SUMS) and member.path not in own and
                member.open_bytes is not None):
            with member.open_bytes() as stream:
                own[member.path] = stream.read()
        else:
            outside.append(member)
    for name in (*ARTIFACT_PACKS, ARTIFACT_UNPACK_LIST, ARTIFACT_SUMS):
        if name not in own:
            raise ArtifactAuditError(f"ARTIFACT_MEMBER_MISSING: {name}")
    files = {name: pin for name, pin in reference.files.items() if name != ARTIFACT_SUMS}
    for name, folder in ARTIFACT_PACKS.items():
        archive = zipfile.ZipFile(io.BytesIO(own[name]))
        _artifact_check_zip_bytes(name, own[name], archive)
        for member in _artifact_zip_members(archive):
            if member.open_bytes is None or not member.path.startswith(folder):
                raise ArtifactAuditError(f"ARTIFACT_PACK_MEMBER: {name} holds {member.path}, not a file of {folder}")
            inside.append(member)
    members = [*outside, *inside]
    _audit_artifact_members(members, replace(reference, files=files))
    if own[ARTIFACT_UNPACK_LIST] != artifact_unpack_list(files, _artifact_build_identity(members)):
        raise ArtifactAuditError(f"ARTIFACT_MEMBER_DIGEST: {ARTIFACT_UNPACK_LIST}")
    pins = {member.path: files[member.path] for member in outside if member.open_bytes is not None}
    pins.update((name, artifact_pin(name, data)) for name, data in own.items() if name != ARTIFACT_SUMS)
    if own[ARTIFACT_SUMS] != artifact_sums(pins):
        raise ArtifactAuditError(f"ARTIFACT_MEMBER_DIGEST: {ARTIFACT_SUMS}")


def _audit_artifact_layout(members: Iterable[ArtifactMember], reference: ArtifactReference) -> None:
    listed = list(members)
    if any(member.path in (*ARTIFACT_PACKS, ARTIFACT_UNPACK_LIST) for member in listed):
        _audit_packed_members(listed, reference)
    else:
        _audit_artifact_members(listed, reference)


def audit_artifact(path: Path, reference: ArtifactReference, *, tar_root: str | None = None) -> None:
    """Audit the closed portable ZIP, Linux ``.tar.gz`` or regular-file directory against approved member pins.

    A gzip file (by its magic, or a ``.tar.gz`` name) is read as the Linux archive: its
    members sit under one top-level folder, ``tar_root`` or else the archive's name
    without ``.tar.gz``, which is stripped before the pins are compared. Its gzip stream
    is read through its trailer first.
    """
    try:
        mode = path.lstat().st_mode
        if path.is_junction() or not (stat.S_ISDIR(mode) or stat.S_ISREG(mode)):
            raise ArtifactAuditError("ARTIFACT_INPUT_TYPE: expected a ZIP, a .tar.gz or a directory")
        if stat.S_ISDIR(mode):
            _audit_artifact_layout(_artifact_directory_members(path), reference)
        elif path.name.endswith(_ARTIFACT_TAR_SUFFIX) or _artifact_is_gzip(path):
            root = _artifact_tar_root(path) if tar_root is None else tar_root
            _artifact_gzip_check(path)
            with tarfile.open(path, mode="r:gz") as tar:
                _audit_artifact_members(_artifact_tar_members(tar, root), reference)
        else:
            with zipfile.ZipFile(path) as archive:
                _audit_artifact_layout(_artifact_zip_members(archive), reference)
                _artifact_check_zip_bytes("the ZIP", path.read_bytes(), archive)
    except (OSError, zipfile.BadZipFile, tarfile.TarError, zlib.error, EOFError, RuntimeError,
            UnicodeDecodeError) as exc:
        raise ArtifactAuditError(f"ARTIFACT_UNREADABLE: {exc}") from exc


def _assigned_literal(node: ast.AST | None) -> str | None:
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return node.value
    if isinstance(node, ast.Call) and node.args:
        function = node.func
        if (
            isinstance(function, ast.Attribute)
            and function.attr == "fromhex"
            and isinstance(node.args[0], ast.Constant)
            and isinstance(node.args[0].value, str)
        ):
            return node.args[0].value
    return None


#: Sources whose key literals take C syntax (an ``.inc`` holds C included by a ``.c``).
C_LIKE_SUFFIXES = frozenset({".c", ".h", ".inc", ".cc", ".cpp", ".cxx", ".hh", ".hpp", ".hxx", ".m", ".mm"})

#: A C integer constant's suffix (``0x00u``, ``255UL``); no hex digit is a suffix letter.
_C_INTEGER_SUFFIX = re.compile(r"[uUlL]+$")


def _is_16_byte_array_text(body: str) -> bool:
    tokens = [_C_INTEGER_SUFFIX.sub("", t.strip()) for t in body.split(",") if t.strip()]
    if len(tokens) != 16:
        return False
    for t in tokens:
        if t.startswith(("0x", "0X")):
            try:
                val = int(t, 16)
                if not (0 <= val <= 255):
                    return False
            except ValueError:
                return False
        elif t.isdigit():
            try:
                val = int(t, 10)
                if not (0 <= val <= 255):
                    return False
            except ValueError:
                return False
        else:
            return False
    return True


def _strip_c_comments(code: str) -> str:
    def replacer(match: re.Match[str]) -> str:
        s = match.group(0)
        if s.startswith("/"):
            return "".join("\n" if c == "\n" else " " for c in s)
        return s

    pattern = re.compile(
        r"//.*?$|/\*.*?\*/|'(?:\\.|[^\\'])*'|\"(?:\\.|[^\\\"])*\"",
        re.DOTALL | re.MULTILINE,
    )
    return re.sub(pattern, replacer, code)


def _c_key_assignment_lines(code: str) -> list[int]:
    clean = _strip_c_comments(code)
    lines: list[int] = []

    # 1. Macro definitions: #define NAME "32hex" or #define NAME { 16 bytes }
    define_pat = re.compile(
        r"^[ \t]*#[ \t]*define[ \t]+([a-zA-Z0-9_]+)[ \t]+(?:(?:"
        r'"([0-9a-fA-F]{32})"'
        r")|\{([^}]+)\})",
        re.MULTILINE,
    )
    for m in define_pat.finditer(clean):
        name = m.group(1)
        hex_val = m.group(2)
        array_val = m.group(3)
        if KEY_NAME.search(name):
            if hex_val:
                lines.append(clean[: m.start()].count("\n") + 1)
            elif array_val and _is_16_byte_array_text(array_val):
                lines.append(clean[: m.start()].count("\n") + 1)

    # 2. Variable declarations/assignments. A key table (``k[2][16] = {{...}, {...}}``) or
    # a struct initializer nests its byte groups, so every innermost brace group of the
    # initializer is checked, not only the text up to the first closing brace.
    var_pat = re.compile(
        r"\b([a-zA-Z_][a-zA-Z0-9_]*)\s*(?:\[[^\]]*\]\s*)*=\s*(?:(?:"
        r'"([0-9a-fA-F]{32})"'
        r")|(\{))",
        re.MULTILINE,
    )
    for m in var_pat.finditer(clean):
        if not KEY_NAME.search(m.group(1)):
            continue
        if m.group(2) or any(
            _is_16_byte_array_text(group) for group in _innermost_brace_groups(clean, m.start(3))
        ):
            lines.append(clean[: m.start()].count("\n") + 1)

    return sorted(set(lines))


def _innermost_brace_groups(text: str, open_index: int) -> list[str]:
    """The body of every brace group with no brace group inside it, in the balanced
    initializer that opens at ``text[open_index]``."""
    groups: list[str] = []
    stack: list[list[int]] = []  # [start, holds a nested group]
    for index in range(open_index, len(text)):
        char = text[index]
        if char == "{":
            if stack:
                stack[-1][1] = 1
            stack.append([index, 0])
        elif char == "}":
            start, nested = stack.pop()
            if not nested:
                groups.append(text[start + 1:index])
            if not stack:
                break
    return groups


def _json_key_assignment_lines(text: str) -> list[int]:
    lines: list[int] = []
    json_pat = re.compile(
        r'"([a-zA-Z0-9_]+)"\s*:\s*(?:(?:"([0-9a-fA-F]{32})")|\[([^\]]+)\])',
        re.MULTILINE,
    )
    for m in json_pat.finditer(text):
        key = m.group(1)
        hex_val = m.group(2)
        array_val = m.group(3)
        if KEY_NAME.search(key):
            if hex_val:
                lines.append(text[: m.start()].count("\n") + 1)
            elif array_val and _is_16_byte_array_text(array_val):
                lines.append(text[: m.start()].count("\n") + 1)
    return sorted(set(lines))


def _py_key_assignment_lines(text: str) -> list[int]:
    try:
        tree = ast.parse(text)
    except SyntaxError:
        return []
    lines: list[int] = []
    for node in ast.walk(tree):
        targets: list[ast.expr] = []
        value: ast.AST | None = None
        if isinstance(node, (ast.Assign, ast.AnnAssign)):
            targets = list(node.targets) if isinstance(node, ast.Assign) else [node.target]
            value = node.value

        is_key_value = False
        literal = _assigned_literal(value)
        if literal is not None and HEX_16_BYTES.fullmatch(literal) is not None:
            is_key_value = True
        elif isinstance(value, ast.Constant) and isinstance(value.value, bytes) and len(value.value) == 16:
            is_key_value = True
        elif isinstance(value, (ast.List, ast.Tuple)) and len(value.elts) == 16:
            if all(
                isinstance(e, ast.Constant) and isinstance(e.value, int) and 0 <= e.value <= 255
                for e in value.elts
            ):
                is_key_value = True
        elif (
            isinstance(value, ast.Call)
            and isinstance(value.func, ast.Name)
            and value.func.id in ("bytes", "bytearray")
        ):
            if value.args and isinstance(value.args[0], (ast.List, ast.Tuple)) and len(value.args[0].elts) == 16:
                if all(
                    isinstance(e, ast.Constant) and isinstance(e.value, int) and 0 <= e.value <= 255
                    for e in value.args[0].elts
                ):
                    is_key_value = True

        if not is_key_value:
            continue

        for target in targets:
            if isinstance(target, ast.Name) and KEY_NAME.search(target.id):
                assert isinstance(node, (ast.Assign, ast.AnnAssign))
                lines.append(node.lineno)
                break
    return sorted(set(lines))


def private_key_assignment_lines(text: str, filename: str = "") -> list[int]:
    ext = ""
    if filename:
        ext = PurePosixPath(filename).suffix.lower()
    if ext in C_LIKE_SUFFIXES:
        return _c_key_assignment_lines(text)
    if ext == ".json":
        return _json_key_assignment_lines(text)
    if ext == ".py":
        return _py_key_assignment_lines(text)

    # Fallback when filename is omitted: try Python parser, then C, then JSON
    py_lines = _py_key_assignment_lines(text)
    if py_lines:
        return py_lines
    c_lines = _c_key_assignment_lines(text)
    if c_lines:
        return c_lines
    return _json_key_assignment_lines(text)


def private_key_literal_lines(rel: str, text: str) -> list[int]:
    """Key-literal lines that fail the audit: every one, except in the reviewed
    public game-key table (``PUBLIC_GAME_KEY_TABLE_PATHS``)."""
    if rel in PUBLIC_GAME_KEY_TABLE_PATHS:
        return []
    return private_key_assignment_lines(text, filename=rel)


# Vendored third-party imports are copied from an upstream pin and kept either
# byte-identical or with minimal documented LOCAL DELTA fixes (see each
# directory's PROVENANCE.md); they carry upstream license/dedication notices
# that omit an SPDX identifier in the first eight lines. The audit classifies
# them via their ledger record and PROVENANCE.md instead of requiring a header
# edit that breaks byte-identity or injects a synthetic SPDX line into upstream
# headers. Project-authored wrappers, stand-ins and selftests remain subject to
# SPDX checks.
SPDX_VENDORED_IMPORT_TREES = (
    "src/rt/atrac3p/libavcodec/",
    "src/rt/atrac3p/libavutil/",
    "src/rt/h264_ffmpeg_sub/libavcodec/",
    "src/rt/h264_ffmpeg_sub/libavutil/",
    "src/rt/h264_ffmpeg_sub/compat/",
    # libchdr and the codecs it carries, kept as upstream wrote them (CRLF normalised to LF and
    # documented LOCAL DELTA fixes; third_party/libchdr/PROVENANCE.md records every upstream blob).
    "third_party/libchdr/",
    # AMD FidelityFX SDK headers (MIT): the notice is in each header comment, without an SPDX
    # line upstream. Imported byte-identical except three LOCAL DELTA headers (the FSR3 upscaler,
    # frame-interpolation and optical-flow ``*_callbacks_hlsl.h``), which keep AMD's notice and
    # carry a modification note; third_party/fidelityfx_sdk/PROVENANCE.md lists every file. The
    # prefix also exempts any later edit or file under the tree, so a new LOCAL DELTA there must
    # keep the upstream notice and add its modification note by hand.
    "third_party/fidelityfx_sdk/",
    # rcheevos 12.5.0 (MIT; its MD5 is zlib): the notices are in LICENSE and each header comment,
    # without SPDX lines upstream; imported byte-identical with documented LOCAL DELTA fixes
    # (third_party/rcheevos/PROVENANCE.md).
    "third_party/rcheevos/",
)

SPDX_VENDORED_IMPORT_PATHS = frozenset({
    # Single-file vendored upstream imports without an SPDX line in the first eight lines;
    # clay.h and minimp3.h carry documented LOCAL DELTA fixes with dated modification notes
    # while keeping their upstream licence/dedication notices (see each directory's PROVENANCE.md).
    "third_party/clay/clay.h",
    "src/rt/minimp3/minimp3.h",
    "third_party/dr_libs/dr_wav.h",
    "third_party/anime4k/Anime4K_Upscale_CNN_x2_M.glsl",
    "third_party/portable-snippets/safe-math/safe-math.h",
    "third_party/stb/stb_image.h",
    # stb_vorbis 1.24 (#2207): public domain or MIT in its own trailing licence text, without an
    # SPDX line upstream; imported byte-identical (third_party/stb/PROVENANCE.md).
    "third_party/stb/stb_vorbis.c",
    # Monocypher declares its SPDX line below the 8-line header window.
    "third_party/monocypher/monocypher-ed25519.c",
    "third_party/monocypher/monocypher-ed25519.h",
    "third_party/monocypher/monocypher.c",
    "third_party/monocypher/monocypher.h",
})

# Authored stand-in headers and lists inside the vendored FFmpeg trees already
# carry an SPDX identifier. Keep enforcing those lineage declarations without
# requiring new SPDX headers on the imported upstream files beside them.
SPDX_VENDORED_IMPORT_HEADER_PATHS = frozenset({
    "src/rt/atrac3p/libavcodec/avcodec.h",
    "src/rt/atrac3p/libavcodec/config.h",
    "src/rt/atrac3p/libavcodec/internal.h",
    "src/rt/atrac3p/libavutil/avconfig.h",
    "src/rt/atrac3p/libavutil/avutil.h",
    "src/rt/atrac3p/libavutil/config.h",
    "src/rt/atrac3p/libavutil/libm.h",
    "src/rt/atrac3p/libavutil/mathematics.h",
    "src/rt/atrac3p/libavutil/thread.h",
    "src/rt/h264_ffmpeg_sub/libavcodec/bsf_list.c",
    "src/rt/h264_ffmpeg_sub/libavcodec/codec_list.c",
    "src/rt/h264_ffmpeg_sub/libavutil/avconfig.h",
    "src/rt/h264_ffmpeg_sub/libavutil/ffversion.h",
})

PROJECT_SPDX_IDENTIFIER = "GPL-3.0-or-later"
SPDX_IDENTIFIER_LINE = re.compile(r"SPDX-License-Identifier:\s*(.*?)\s*(?:\*/)?\s*$")


def _spdx_required(path: str) -> bool:
    pure = PurePosixPath(path)
    if pure.suffix.lower() not in SOURCE_EXTENSIONS:
        return False
    if path.startswith(SPDX_VENDORED_IMPORT_TREES) or path in SPDX_VENDORED_IMPORT_PATHS:
        return False
    if path.startswith(("src/", "tools/", "tests/native/")):
        return True
    return len(pure.parts) == 1


def _spdx_identifiers(raw_bytes: bytes) -> list[str]:
    try:
        lines = raw_bytes.decode("utf-8-sig").splitlines()[:8]
    except UnicodeDecodeError:
        return []
    return [match.group(1) for line in lines if (match := SPDX_IDENTIFIER_LINE.search(line))]


# FSR 3's passes, embedded by tools/shader_embed.py from AMD's HLSL with the pinned DXC
# (FSR3_SHADERS, and FSR3FG_SHADERS for frame generation). Like the GLSL embeddings below they
# carry no comment text; their sources are imports whose notice is AMD's MIT header
# (third_party/fidelityfx_sdk/PROVENANCE.md).
SPDX_DXC_EMBEDDING_SOURCES = {
    f"src/rt/gpu_sdl3vk/fsr3_{name}_comp.inc":
        f"third_party/fidelityfx_sdk/upscalers/fsr3/internal/shaders/ffx_fsr3upscaler_{name}_pass.hlsl"
    for name in (
        "prepare_inputs", "luma_pyramid", "shading_change_pyramid", "shading_change",
        "prepare_reactivity", "luma_instability", "accumulate", "rcas",
    )
}
SPDX_DXC_EMBEDDING_SOURCES.update({
    f"src/rt/gpu_sdl3vk/fsr3fg_{name}_comp.inc":
        f"third_party/fidelityfx_sdk/framegeneration/fsr3/internal/shaders/{source}.hlsl"
    for name, source in (
        ("fi_reconstruct_and_dilate", "ffx_frameinterpolation_reconstruct_and_dilate_pass"),
        ("fi_setup", "ffx_frameinterpolation_setup_pass"),
        ("fi_reconstruct_previous_depth", "ffx_frameinterpolation_reconstruct_previous_depth_pass"),
        ("fi_game_motion_vector_field", "ffx_frameinterpolation_game_motion_vector_field_pass"),
        ("fi_optical_flow_vector_field", "ffx_frameinterpolation_optical_flow_vector_field_pass"),
        ("fi_disocclusion_mask", "ffx_frameinterpolation_disocclusion_mask_pass"),
        ("fi_interpolation", "ffx_frameinterpolation_pass"),
        ("fi_compute_inpainting_pyramid", "ffx_frameinterpolation_compute_inpainting_pyramid_pass"),
        ("fi_inpainting", "ffx_frameinterpolation_inpainting_pass"),
        ("fi_compute_game_vector_field_inpainting_pyramid",
         "ffx_frameinterpolation_compute_game_vector_field_inpainting_pyramid_pass"),
        ("of_prepare_luma", "ffx_opticalflow_prepare_luma_pass"),
        ("of_compute_luminance_pyramid", "ffx_opticalflow_compute_luminance_pyramid_pass"),
        ("of_generate_scd_histogram", "ffx_opticalflow_generate_scd_histogram_pass"),
        ("of_compute_scd_divergence", "ffx_opticalflow_compute_scd_divergence_pass"),
        ("of_compute_optical_flow_advanced_v5", "ffx_opticalflow_compute_optical_flow_advanced_pass_v5"),
        ("of_filter_optical_flow_v5", "ffx_opticalflow_filter_optical_flow_pass_v5"),
        ("of_scale_optical_flow_advanced_v5", "ffx_opticalflow_scale_optical_flow_advanced_pass_v5"),
    )
})


# SPIR-V embeddings generated by tools/shader_embed.py are bare uint32 word
# arrays whose byte-exact contract admits no comment text. Their lineage is
# carried by (and audited on) the GLSL source each one is compiled from.
SPDX_GENERATED_EMBEDDING_SOURCES = {
    "src/rt/gpu_sdl3vk/psp_frag.inc": "src/rt/gpu_sdl3vk/shaders/psp.frag",
    "src/rt/gpu_sdl3vk/psp_frag_rmw.inc": "src/rt/gpu_sdl3vk/shaders/psp.frag",
    "src/rt/gpu_sdl3vk/psp_light_frag.inc": "src/rt/gpu_sdl3vk/shaders/psp.frag",
    "src/rt/gpu_sdl3vk/psp_vert.inc": "src/rt/gpu_sdl3vk/shaders/psp.vert",
    "src/rt/gpu_sdl3vk/psp_light_vert.inc": "src/rt/gpu_sdl3vk/shaders/psp.vert",
    "src/rt/gpu_sdl3vk/psp_tnl_vert.inc": "src/rt/gpu_sdl3vk/shaders/psp_tnl.vert",
    "src/rt/gpu_sdl3vk/ace_match_comp.inc": "src/rt/gpu_sdl3vk/shaders/ace_match.comp",
    "src/rt/gpu_sdl3vk/ace_compose_comp.inc": "src/rt/gpu_sdl3vk/shaders/ace_compose.comp",
    "src/rt/gpu_sdl3vk/ace_measure_comp.inc": "src/rt/gpu_sdl3vk/shaders/ace_measure.comp",
    "src/rt/gpu_sdl3vk/fsr1_easu_comp.inc": "src/rt/gpu_sdl3vk/shaders/fsr1_easu.comp",
    "src/rt/gpu_sdl3vk/fsr1_rcas_comp.inc": "src/rt/gpu_sdl3vk/shaders/fsr1_rcas.comp",
    "src/rt/gpu_sdl3vk/anime4k_cnn_x2_m_0_comp.inc": "src/rt/gpu_sdl3vk/shaders/anime4k_cnn_x2_m_0.comp",
    "src/rt/gpu_sdl3vk/anime4k_cnn_x2_m_1_comp.inc": "src/rt/gpu_sdl3vk/shaders/anime4k_cnn_x2_m_1.comp",
    "src/rt/gpu_sdl3vk/anime4k_cnn_x2_m_2_comp.inc": "src/rt/gpu_sdl3vk/shaders/anime4k_cnn_x2_m_2.comp",
    "src/rt/gpu_sdl3vk/anime4k_cnn_x2_m_3_comp.inc": "src/rt/gpu_sdl3vk/shaders/anime4k_cnn_x2_m_3.comp",
    "src/rt/gpu_sdl3vk/anime4k_cnn_x2_m_4_comp.inc": "src/rt/gpu_sdl3vk/shaders/anime4k_cnn_x2_m_4.comp",
    "src/rt/gpu_sdl3vk/anime4k_cnn_x2_m_5_comp.inc": "src/rt/gpu_sdl3vk/shaders/anime4k_cnn_x2_m_5.comp",
    "src/rt/gpu_sdl3vk/anime4k_cnn_x2_m_6_comp.inc": "src/rt/gpu_sdl3vk/shaders/anime4k_cnn_x2_m_6.comp",
    "src/rt/gpu_sdl3vk/anime4k_cnn_x2_m_7_comp.inc": "src/rt/gpu_sdl3vk/shaders/anime4k_cnn_x2_m_7.comp",
    "src/rt/gpu_sdl3vk/anime4k_cnn_x2_m_8_comp.inc": "src/rt/gpu_sdl3vk/shaders/anime4k_cnn_x2_m_8.comp",
    "src/rt/gpu_sdl3vk/hdr10_comp.inc": "src/rt/gpu_sdl3vk/shaders/hdr10.comp",
}


def _spdx_provenance_findings(path: str, record: dict, raw_bytes: bytes) -> list[Finding]:
    """Check source SPDX declarations against the public provenance class.

    The public profile supplies the audited path set and the public provenance
    ledger supplies each path's class and, for inherited sources, its license.
    Authored stand-in files under vendored FFmpeg trees that carry an SPDX line
    are checked too, while imported upstream files (byte-identical or minimal
    documented LOCAL DELTA) remain exempt from acquiring one.
    """
    classification = record.get("classification")
    pure = PurePosixPath(path)
    if pure.suffix.lower() not in SPDX_PROVENANCE_SOURCE_EXTENSIONS and pure.name not in SPDX_PROVENANCE_SOURCE_NAMES:
        return []

    if path in SPDX_GENERATED_EMBEDDING_SOURCES or path in SPDX_DXC_EMBEDDING_SOURCES:
        return []
    identifiers = _spdx_identifiers(raw_bytes)
    if classification == "project_authored_attested":
        if not identifiers and not _spdx_required(path):
            return []
        wrong = [identifier for identifier in identifiers if identifier != PROJECT_SPDX_IDENTIFIER]
        if not identifiers or wrong:
            actual = ", ".join(identifiers) if identifiers else "missing"
            return [Finding(
                "SPDX_PROJECT_LICENSE",
                path,
                f"project-authored source must declare {PROJECT_SPDX_IDENTIFIER}; found {actual}",
            )]
    elif classification == "upstream_derived":
        vendored_import = (
            path.startswith(SPDX_VENDORED_IMPORT_TREES)
            or path in SPDX_VENDORED_IMPORT_PATHS
        )
        if not identifiers and vendored_import and path not in SPDX_VENDORED_IMPORT_HEADER_PATHS:
            return []
        evidence = record.get("evidence")
        expected = evidence.get("license") if isinstance(evidence, dict) else None
        if not isinstance(expected, str) or not expected or expected == "see NOTICE.md":
            return [Finding("SPDX_UPSTREAM_LICENSE_UNKNOWN", path, "upstream provenance does not name an SPDX license")]
        if expected not in identifiers:
            return [Finding(
                "SPDX_UPSTREAM_LINEAGE",
                path,
                f"upstream SPDX lineage {expected} is missing from the source header",
            )]
    return []


#: Known, unresolved contradictory lineage claims tracked under Issue #342.
#: The publication audit gate enforces that any contradiction must be listed
#: here with a reason and issue tracking, and that no stale exceptions remain.
LINEAGE_CONTRADICTION_EXCEPTIONS: dict[str, dict[str, str | int]] = {
    "src/rt/evf.h": {
        "issue": "#342",
        "reason": "header declares derivation from PPSSPP while ledger classifies as project_authored_attested (behavior-informed)",
    },
    "tools/gen_nidnames.py": {
        "issue": "#342",
        "reason": "header declares derivation from sal063 while ledger classifies as project_authored_attested",
    },
}

LINEAGE_DERIVED_LINE = re.compile(
    r"^\s*(?://|#|/\*|\*)\s*(?:.*?\b)?(?:"
    r"(?:derived\s+from|ported\s+from)\s+(?!(?:the|this|a|an|its|each|our)\b)([A-Za-z0-9_.-]+(?:/[A-Za-z0-9_.-]+)?)"
    r"|based\s+on\s+(?:.*?\b)?(?:ppsspp|sal063|jpcsp|upstream|[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+)"
    r"|(?:ports?|porting)\s+(?:of\s+)?(?:ppsspp|sal063|jpcsp)\b"
    r"|(?:ppsspp|sal063|jpcsp)\s+(?:port|derived|derivative)\b"
    r")",
    re.IGNORECASE,
)

LINEAGE_INDEPENDENT_LINE = re.compile(
    r"^\s*(?://|#|/\*|\*)\s*(?:.*?\b)?(?:"
    r"\b(?:independently?\s+(?:authored|implemented|developed|written)"
    r"|(?:authored|implemented|developed|written)\s+independently"
    r"|clean[- ]room"
    r"|independent\s+implementation)\b"
    r")",
    re.IGNORECASE,
)


def _lineage_contradiction_findings(
    path: str,
    record: dict,
    raw_bytes: bytes,
    exceptions: dict[str, dict[str, str | int]] | None = None,
) -> tuple[list[Finding], bool]:
    """Detect contradictory lineage claims between source headers and ledger classification.

    Flags a source file whose header declares upstream derivation while its public
    ledger classification is project-authored or independent, or whose header claims
    independence while its ledger classification is upstream-derived.
    """
    pure = PurePosixPath(path)
    if pure.suffix.lower() not in SPDX_PROVENANCE_SOURCE_EXTENSIONS and pure.name not in SPDX_PROVENANCE_SOURCE_NAMES:
        return [], False

    if path in SPDX_GENERATED_EMBEDDING_SOURCES or path in SPDX_DXC_EMBEDDING_SOURCES:
        return [], False

    try:
        lines = raw_bytes.decode("utf-8-sig").splitlines()[:15]
    except UnicodeDecodeError:
        return [], False

    derived_match: str | None = None
    indep_match: str | None = None
    for line in lines:
        if derived_match is None and (m := LINEAGE_DERIVED_LINE.search(line)):
            derived_match = m.group(0).strip()
        if indep_match is None and (m := LINEAGE_INDEPENDENT_LINE.search(line)):
            indep_match = m.group(0).strip()

    classification = record.get("classification")
    is_contradiction = False
    detail = ""

    if classification == "project_authored_attested" and derived_match is not None:
        is_contradiction = True
        detail = (
            f"source header indicates upstream derivation ({derived_match!r}) "
            f"while ledger classification is {classification!r}"
        )
    elif classification == "upstream_derived" and indep_match is not None:
        is_contradiction = True
        detail = (
            f"source header claims independence ({indep_match!r}) "
            f"while ledger classification is {classification!r}"
        )

    if not is_contradiction:
        return [], False

    effective_exceptions = exceptions if exceptions is not None else LINEAGE_CONTRADICTION_EXCEPTIONS
    if path in effective_exceptions:
        exc_entry = effective_exceptions[path]
        if not isinstance(exc_entry, dict) or not exc_entry.get("issue") or not exc_entry.get("reason"):
            return [Finding(
                "LINEAGE_EXCEPTION_INVALID",
                path,
                f"lineage contradiction exception for {path} must specify 'issue' and 'reason'",
            )], True
        return [], True

    return [Finding("LINEAGE_CONTRADICTION", path, detail)], True


def _stale_lineage_exception_findings(
    exceptions: dict[str, dict[str, str | int]],
    matched_exceptions: set[str],
    entry_by_path: dict[str, GitEntry] | None = None,
    policy_include_paths: set[str] | None = None,
    is_custom_exceptions: bool = False,
) -> list[Finding]:
    """Fail on any lineage contradiction exception whose contradiction no longer exists."""
    findings: list[Finding] = []
    for exc_path, info in sorted(exceptions.items()):
        if not isinstance(info, dict) or not info.get("issue") or not info.get("reason"):
            findings.append(Finding(
                "LINEAGE_EXCEPTION_INVALID",
                exc_path,
                "lineage contradiction exception must specify 'issue' and 'reason'",
            ))
        if exc_path in matched_exceptions:
            continue
        if is_custom_exceptions:
            findings.append(Finding(
                "LINEAGE_CONTRADICTION_STALE",
                exc_path,
                f"lineage contradiction exception for {exc_path} is stale; no contradictory lineage claim found in source header",
            ))
        elif entry_by_path is not None and policy_include_paths is not None:
            if exc_path in entry_by_path and exc_path in policy_include_paths:
                findings.append(Finding(
                    "LINEAGE_CONTRADICTION_STALE",
                    exc_path,
                    f"lineage contradiction exception for {exc_path} is stale; no contradictory lineage claim found in source header",
                ))
            elif len(entry_by_path) > 50:
                findings.append(Finding(
                    "LINEAGE_CONTRADICTION_STALE",
                    exc_path,
                    f"lineage contradiction exception for {exc_path} is stale; path not found in audited source",
                ))
    return findings


def _text(path: Path) -> str | None:
    try:
        return path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError):
        return None


class _IndexView:
    """The staged tree an index audit publishes: its paths and their exact blob bytes.

    An index audit checks what the commit would hold, so the whole-tree checks (required files,
    NOTICE links, workflow action pins, debt budgets) read the index here instead of the
    worktree, whose copies may differ from the staged blobs or exist only on disk. The audited
    entries count too: an index audit that includes untracked files audits their disk bytes.
    Outside a Git repository (a plain directory audited as untracked entries) there is no
    index, and the view is exactly the audited entries.
    """

    def __init__(self, repo_root: Path, entries: list[GitEntry]) -> None:
        self.repo_root = repo_root
        self.content_map: dict[str, tuple[bytes | None, str | None]] = {}
        try:
            listed = _git_output(["ls-files", "-z", "--cached"], repo_root=repo_root)
        except (OSError, RuntimeError):
            listed = ""
        self.paths = {path for path in listed.split("\x00") if path}
        self.paths.update(entry.path for entry in entries)
        self.dirs = {parent.as_posix() for path in self.paths for parent in PurePosixPath(path).parents}

    def is_file(self, rel: str) -> bool:
        return rel in self.paths

    def exists(self, rel: str) -> bool:
        rel = posixpath.normpath(rel)
        return rel in self.paths or rel in self.dirs

    def text(self, rel: str) -> str | None:
        raw: bytes | None
        if rel in self.content_map:
            raw, _error = self.content_map[rel]
        elif rel in self.paths:
            proc = subprocess.run(
                ["git", "cat-file", "blob", f":{rel}"],
                cwd=self.repo_root,
                env=isolated_git_env(root=self.repo_root),
                capture_output=True,
                check=False,
            )
            raw = proc.stdout if proc.returncode == 0 else None
        else:
            raw = None
        if raw is None:
            return None
        try:
            return raw.decode("utf-8")
        except UnicodeDecodeError:
            return None


def _notice_link_findings(repo_root: Path = ROOT, index_view: _IndexView | None = None) -> list[Finding]:
    notice = repo_root / "NOTICE.md"
    text = index_view.text("NOTICE.md") if index_view is not None else _text(notice)
    if text is None:
        return [Finding("NOTICE", "NOTICE.md", "missing or unreadable")]
    findings = []
    for target in MARKDOWN_LINK.findall(text):
        if re.match(r"^[a-z][a-z0-9+.-]*:", target, re.IGNORECASE) or target.startswith("#"):
            continue
        target_path = target.split("#", 1)[0]
        if not target_path:
            continue
        if index_view is not None:
            present = index_view.exists(target_path)
        else:
            present = (notice.parent / target_path).exists()
        if not present:
            findings.append(Finding("NOTICE_LINK", "NOTICE.md", f"missing link target: {target_path}"))
    return findings


def _action_pin_findings(
    repo_root: Path = ROOT,
    audited_paths: set[str] | None = None,
    index_view: _IndexView | None = None,
) -> list[Finding]:
    findings = []
    workflows: list[tuple[str, Path | None]] = []
    if index_view is not None:
        for rel in sorted(index_view.paths):
            pure = PurePosixPath(rel)
            if pure.parent.as_posix() == ".github/workflows" and fnmatch.fnmatchcase(pure.name, "*.y*ml"):
                workflows.append((rel, None))
    else:
        workflow_dir = repo_root / ".github" / "workflows"
        if workflow_dir.is_dir():
            workflows = [(path.relative_to(repo_root).as_posix(), path) for path in sorted(workflow_dir.glob("*.y*ml"))]
    for rel, path in workflows:
        if audited_paths is not None and rel not in audited_paths:
            continue
        if path is not None:
            text = _text(path) or ""
        else:
            text = (index_view.text(rel) if index_view is not None else None) or ""
        for match in ACTION_USE.finditer(text):
            use = match.group(1).strip("'\"")
            if use.startswith(("./", "docker://")):
                continue
            if not FULL_SHA_ACTION.fullmatch(use):
                findings.append(Finding("ACTION_PIN", rel, f"action is not pinned to a full SHA: {use}"))
    return findings


def _debt_budget_findings(
    repo_root: Path = ROOT,
    paths: list[str] | None = None,
    index_view: _IndexView | None = None,
) -> list[Finding]:
    """Audit unmanaged debt surfaces against non-increasing budgets (Finding 11 O-11).

    Fails when any of the three measured surfaces (ruff select families,
    first-party debt markers, or PowerShell SilentlyContinue) exceeds its configured ceiling.
    """
    findings: list[Finding] = []

    # 1. Ruff select rule families (pyproject.toml)
    def present(rel: str) -> bool:
        return index_view.is_file(rel) if index_view is not None else (repo_root / rel).is_file()

    def read(rel: str) -> str | None:
        return index_view.text(rel) if index_view is not None else _text(repo_root / rel)

    if present("pyproject.toml"):
        text = read("pyproject.toml") or ""
        m = re.search(r"select\s*=\s*\[(.*?)\]", text, re.DOTALL)
        if m:
            items = re.findall(r'["\']([a-zA-Z0-9_-]+)["\']', m.group(1))
            obs = len(items)
            ceiling = DEBT_BUDGETS["ruff_select_rule_families"]
            if obs > ceiling:
                findings.append(
                    Finding("DEBT_BUDGET", "pyproject.toml",
                            f"Ruff select rule families count {obs} exceeds debt ceiling {ceiling}")
                )

    # 2. First-party debt markers
    # Vendored upstream code (byte-identical or LOCAL DELTA) and local build/staging
    # directories are excluded because upstream comments are not first-party debt.
    marker_pat = re.compile(r"\b(?:" + r"TO" + r"DO|FIX" + r"ME|HA" + r"CK)\b")
    excluded_prefixes = (
        "third_party/",
        "src/rt/atrac3p/libavcodec/",
        "src/rt/h264_ffmpeg_sub/libavcodec/",
        "src/rt/h264_ffmpeg_sub/libavutil/",
        "src/rt/minimp3/minimp3.h",
        "build/",
        "fs/",
    )
    all_paths = paths
    if all_paths is None:
        try:
            res = subprocess.run(
                ["git", "ls-files"],
                cwd=repo_root,
                env=isolated_git_env(root=repo_root),
                capture_output=True,
                text=True,
                check=True,
            )
            all_paths = [f.strip().replace("\\", "/") for f in res.stdout.splitlines() if f.strip()]
        except Exception:
            all_paths = []
    todo_count = 0
    for rel in all_paths:
        if any(rel.startswith(p) for p in excluded_prefixes):
            continue
        if not present(rel):
            continue
        file_text = read(rel)
        if file_text is None:
            continue
        for line in file_text.splitlines():
            if marker_pat.search(line):
                todo_count += 1
    ceiling = DEBT_BUDGETS["first_party_todos"]
    if todo_count > ceiling:
        findings.append(
            Finding("DEBT_BUDGET", "tools/publish_audit.py",
                    f"First-party debt marker count {todo_count} exceeds debt ceiling {ceiling}")
        )

    # 3. PowerShell SilentlyContinue
    ps_pat = re.compile(r"SilentlyContinue", re.IGNORECASE)
    ps_count = 0
    for rel in all_paths:
        if not rel.endswith(".ps1"):
            continue
        if not present(rel):
            continue
        script_text = read(rel)
        if script_text is None:
            continue
        script_count = len(ps_pat.findall(script_text))
        ps_count += script_count
        script_ceiling = POWERSHELL_SILENTLY_CONTINUE_INVENTORY.get(
            POWERSHELL_SILENTLY_CONTINUE_MOVES.get(rel, rel), 0)
        if script_count > script_ceiling:
            findings.append(
                Finding("DEBT_BUDGET", rel,
                        f"PowerShell SilentlyContinue count {script_count} exceeds this "
                        f"script's debt ceiling {script_ceiling}")
            )
    ceiling = DEBT_BUDGETS["powershell_silently_continue"]
    if ps_count > ceiling:
        findings.append(
            Finding("DEBT_BUDGET", "tools/nk_manager.ps1",
                    f"PowerShell SilentlyContinue count {ps_count} exceeds debt ceiling {ceiling}")
        )

    return findings


#: Findings that a stale generated control file produces, and the one command that
#: regenerates every control. A new or removed public path is not stale output: the
#: refresh refuses it and names the maintainer route instead.
STALE_CONTROL_CODES = frozenset({"PROVENANCE_CONTENT_MISMATCH", "POLICY_EXPORT_STALE"})
STALE_CONTROL_FIX = (
    "fix stale generated controls with: python tools/regen_all.py "
    "(stage your changes first; a new or removed public path follows "
    "docs/PUBLICATION_READINESS.md instead)"
)


# ---------------------------------------------------------------------------
# Admission pending (rules relief, owner decision 2026-12-01)
# ---------------------------------------------------------------------------
#
# A new file is a new public path, and only the maintainer's admission makes it
# one. Until then the local hooks used to refuse the commit and the push, so a
# maintainer's agent could not open even a Draft before the admission, while a
# contributor pushing from a fork got admitted later. With
# ``--admission-pending-base`` the local audit reports the findings that only
# say "not admitted yet" as a warning for a path the branch adds, and the push
# goes ahead. Nothing else changes: every other finding stays fatal, a path
# with any other finding keeps all of its findings fatal, a name that
# ``policy_sync.py --apply`` never adds on its own stays fatal, a hosted run
# (``GITHUB_ACTIONS=true``, as in the hygiene job that runs these hooks) ignores
# the option, and the hosted **Trusted provenance attestation** runs this audit
# with ``--committed-tree``, which refuses the option, so an unadmitted path
# still cannot land.

#: The findings an unadmitted new path produces: not classified by the profile (and so not
#: public scope), or, once the profile lists it, no entry in the provenance ledger.
ADMISSION_PENDING_CODES = frozenset({"POLICY_UNCLASSIFIED", "UNRESOLVED_PUBLIC", "PROVENANCE_MISSING"})
ADMISSION_PENDING_NOTE = (
    "the branch adds this path and the maintainer has not admitted it yet; the push may go ahead, and the "
    "pull request's Trusted provenance attestation stays red until the admission "
    "(docs/PUBLICATION_READINESS.md, \"Pushing before admission\")"
)


def admission_base_commit(ref: str, repo_root: Path) -> str:
    """The local hooks' admission base. Raise if it cannot be read."""
    from policy_sync import admission_base  # noqa: PLC0415

    base: str | None = admission_base(repo_root, ref, env=isolated_git_env(root=repo_root))
    if base is None:
        raise RuntimeError(f"cannot read the admission base for {ref!r}")
    return base


def admission_base_paths(ref: str, repo_root: Path) -> frozenset[str]:
    """Every path of the admission base.

    Raises ``RuntimeError`` when the base cannot be read (no such ref, no common history, no commit yet); the
    caller then treats no path as pending.
    """
    base = admission_base_commit(ref, repo_root)
    listing = subprocess.run(
        ["git", "ls-tree", "-r", "-z", "--full-tree", "--name-only", f"{base}^{{tree}}"], cwd=repo_root,
        env=isolated_git_env(root=repo_root), capture_output=True, check=False,
    )
    if listing.returncode != 0:
        raise RuntimeError(f"git ls-tree of the merge base {base} failed")
    return frozenset(item.decode("utf-8", errors="surrogateescape") for item in listing.stdout.split(b"\0") if item)


def split_admission_pending(
    findings: list[Finding], base_paths: frozenset[str],
) -> tuple[list[Finding], list[Finding]]:
    """``(fatal, pending)``: the findings of a path the branch adds that only say it is not admitted yet.

    A path's findings are pending only when all of these hold: the base does not carry the path; its name is
    not one ``policy_sync.py --apply`` never adds on its own (fonts, binary formats, PGF/PGD, keys and secrets,
    oracle and private-input names); every finding it has is in ``ADMISSION_PENDING_CODES``; and an
    ``UNRESOLVED_PUBLIC`` comes with the ``POLICY_UNCLASSIFIED`` that causes it. Anything else keeps every
    finding of that path fatal.
    """
    from policy_sync import is_high_risk  # noqa: PLC0415  (only this option needs it)

    codes: dict[str, set[str]] = {}
    for finding in findings:
        codes.setdefault(finding.path, set()).add(finding.code)
    pending_paths = {
        path for path, found in codes.items()
        if path not in base_paths
        and not is_high_risk(path)
        and found <= ADMISSION_PENDING_CODES
        and ("UNRESOLVED_PUBLIC" not in found or "POLICY_UNCLASSIFIED" in found)
    }
    fatal = [finding for finding in findings if finding.path not in pending_paths]
    pending = [finding for finding in findings if finding.path in pending_paths]
    return fatal, pending


#: Text bytes the repository governs as UTF-8 without BOM, LF, final newline.
#: `.gitattributes` normalises on commit, so the index is clean by construction
#: and these findings fire almost entirely in worktree audits -- which is the
#: point. A CRLF-polluted checkout produces content hashes that disagree with the
#: provenance ledger, and the resulting wall of PROVENANCE_CONTENT_MISMATCH says
#: nothing about the real cause. Naming the cause turns a confusing hash failure
#: into a one-line diagnosis.
TEXT_HYGIENE_EXEMPT_SUFFIXES = frozenset({".dat", ".bin", ".png", ".jpg", ".jpeg",
                                          ".gif", ".ico", ".mp4", ".pdf", ".zip", ".ttf",
                                          ".otf", ".woff", ".woff2", ".spv", ".wav",
                                          ".ogg", ".prx", ".pbp", ".elf"})

# Upstream byte-identical text can have source formatting that the repository
# does not control. This exact hash exception preserves Clay's untouched
# upstream LICENSE.md bytes while keeping the general final-newline check.
TEXT_HYGIENE_FINAL_NEWLINE_EXCEPTIONS = {
    "third_party/clay/LICENSE.md": "5dd30f9f52093076b7574458f5efb8242fe6cbbd4669d4a2914e7616810d0df8",
    "third_party/fidelityfx_sdk/LICENSE-AMD.md": "410f9c138e766e846acf2dc93db768198def0293a017d7e3296815b451688dbe",
    # The SPDX 2.3 schema and its CC-BY-3.0 licence end without a newline upstream and are kept
    # byte-identical (third_party/spdx/PROVENANCE.md).
    "third_party/spdx/LICENSE": "017e38491cccbd2bdb6da0a32a33db9ec245b5dab30fdcd09f2c742c975e5b35",
    "third_party/spdx/spdx-schema-2.3.json": "239208b7ac287b3cf5d9a9af23f9d69863971102a5e1587a27a398b43490b89b",
}


def _text_hygiene_is_text_suffix(path: str) -> bool:
    """Return whether a path is governed text rather than an explicitly binary suffix."""
    return PurePosixPath(path).suffix.lower() not in TEXT_HYGIENE_EXEMPT_SUFFIXES


def check_text_hygiene(content_map: dict[str, tuple[bytes | None, str | None]]) -> list[Finding]:
    """Flag encoding and line-ending drift in LF-governed tracked text.

    Encoding is checked before the binary heuristic. UTF-16 text commonly contains
    NUL bytes, so looking for binary content first would silently skip it. A
    text-suffixed path whose bytes are not decodable as UTF-8 is also a finding:
    otherwise a candidate can hide a private path (or any other invalid text) in
    an undecodable blob while the text block treats it as binary and moves on.
    Explicitly binary suffixes remain exempt.
    """
    findings: list[Finding] = []
    for path in sorted(content_map):
        data, read_error = content_map[path]
        if read_error:
            continue
        if not data or not _text_hygiene_is_text_suffix(path):
            continue
        if data[:2] in (b"\xff\xfe", b"\xfe\xff"):
            findings.append(Finding(
                "TEXT_ENCODING_UTF16", path,
                "file is UTF-16; repository text is UTF-8 without BOM"))
            continue
        if data[:3] == b"\xef\xbb\xbf":
            findings.append(Finding(
                "TEXT_ENCODING_BOM", path,
                "file begins with a UTF-8 BOM; repository text is UTF-8 without BOM"))
            continue
        try:
            data.decode("utf-8")
        except UnicodeDecodeError as error:
            findings.append(Finding(
                "TEXT_ENCODING_UNDECODABLE", path,
                f"text-suffixed file is not valid UTF-8: {error}"))
            continue
        if _is_binary_bytes(data):
            continue
        if b"\r\n" in data:
            findings.append(Finding(
                "TEXT_LINE_ENDING_CRLF", path,
                "file contains CRLF; repository text is LF (.gitattributes eol=lf). "
                "A writer used a host default instead of an explicit LF newline"))
        expected_hash = TEXT_HYGIENE_FINAL_NEWLINE_EXCEPTIONS.get(path)
        byte_exact_exception = (
            expected_hash is not None
            and hashlib.sha256(data).hexdigest() == expected_hash
        )
        if not data.endswith(b"\n") and not byte_exact_exception:
            findings.append(Finding(
                "TEXT_FINAL_NEWLINE", path,
                "text file does not end with a newline"))
    return findings


PUBLISHED_PACKAGE_DIR = "assets/enhancements/"
# Root keys that make a JSON document an enhancement package (or its private symbol map).
_PACKAGE_MARKERS = (b'"sites"', b'"data_sites"', b'"site_map"', b'"executable_sha256"')
_PUBLISHED_PACKAGE_NAME = re.compile(r"^[a-z]{4}[0-9]{5}-[a-z0-9][a-z0-9-]{0,31}\.json$")
# The private files an author keeps beside a version 2 package (ENHANCEMENT_CONTRACT.md 9.11): the
# candidate sites a tool proposed, and the evidence for each site. They hold values and
# measurements read from the game, so a file with either name is refused wherever it is. The name
# is the package's own, <disc id>-<kind>, before `.candidates.json` or `.evidence.json`
# (enhancement_package.private_sidecar_kind): another file that only ends in those words is not a
# package's file and is not judged here.
_PACKAGE_PRIVATE_FILES = {
    "candidates": ("ENHANCEMENT_CANDIDATES_FILE", "candidates file"),
    "evidence": ("ENHANCEMENT_EVIDENCE_SIDECAR", "evidence sidecar"),
}


def check_enhancement_packages(content_map: dict[str, tuple[bytes | None, str | None]]) -> list[Finding]:
    """Refuse any enhancement package that could carry game bytes (ENHANCEMENT_CONTRACT.md 5.1).

    A package is public only as a published package under assets/enhancements/: its disc,
    a site map of names to addresses, declared transforms and executable-keyed stock
    digests, every property allowlisted by tools/enhancement_package.py. A private
    declaration, a `.symbols.json` symbol map, a package's `<disc id>-<kind>.candidates.json`
    candidates file or `<disc id>-<kind>.evidence.json` evidence sidecar, a package elsewhere
    in the tree, or a published package with values read from the game or bytes written into
    its text is a finding. A package under assets/enhancements/ whose status is
    "experimental" is not site data (ENHANCEMENT_CONTRACT.md 5.2): only its file name and a
    claim of the published form are checked here.
    """
    import enhancement_package  # noqa: PLC0415 - only this check needs the package validator

    findings: list[Finding] = []
    for path in sorted(content_map):
        data, read_error = content_map[path]
        name = PurePosixPath(path).name
        lower = name.lower()
        in_dir = path.startswith(PUBLISHED_PACKAGE_DIR)
        if lower.endswith(".symbols.json"):
            findings.append(Finding(
                "ENHANCEMENT_SYMBOL_MAP", path,
                "a package's private symbol map is never published; a published package carries its own site_map"))
            continue
        private_kind = enhancement_package.private_sidecar_kind(name)
        if private_kind is not None:
            code, what = _PACKAGE_PRIVATE_FILES[private_kind]
            findings.append(Finding(
                code, path, f"a package's {what} is the author's private file and is never published"))
            continue
        # The folder holds published packages and nothing else, whatever a file's extension.
        if in_dir and ("/" in path[len(PUBLISHED_PACKAGE_DIR):] or not _PUBLISHED_PACKAGE_NAME.match(name)):
            findings.append(Finding(
                "ENHANCEMENT_PACKAGE_NAME", path,
                f"{PUBLISHED_PACKAGE_DIR} holds only published packages, each named <disc id, lowercase>-<kind>.json "
                "(for example ucus12345-60hz.json)"))
            continue
        if read_error or data is None:
            if in_dir:
                findings.append(Finding("ENHANCEMENT_PACKAGE_UNREADABLE", path, f"cannot be read: {read_error}"))
            continue
        if not lower.endswith(".json"):
            continue
        if not in_dir and not any(marker in data for marker in _PACKAGE_MARKERS):
            continue
        try:
            text = data.decode("utf-8")
            # Before decoding, which recurses once per level (#4277).
            enhancement_package._check_json_nesting(text, "the file")
            document = json.loads(text)
        except (UnicodeDecodeError, json.JSONDecodeError) as error:
            if in_dir:
                findings.append(Finding("ENHANCEMENT_PACKAGE_UNREADABLE", path, f"not JSON: {error}"))
            continue
        except ValueError as error:
            # Nested too deep, or an integer longer than Python converts (#5473). The text may still
            # be a package, so it is a finding wherever the file is, never passed over.
            findings.append(Finding("ENHANCEMENT_PACKAGE_UNREADABLE", path, f"cannot be judged: {error}"))
            continue
        if not in_dir:
            if isinstance(document, dict) and "schema_version" in document and (
                    "sites" in document or "data_sites" in document or "site_map" in document):
                findings.append(Finding(
                    "ENHANCEMENT_PACKAGE_OUTSIDE_DIR", path,
                    f"an enhancement package is public only as a published package under {PUBLISHED_PACKAGE_DIR}"))
            continue
        if isinstance(document, dict) and document.get("status") == "experimental":
            # The Experimental lane is not the published site-data form (section 5.2).
            # Its executable pin and declared memory ranges are the public boundary,
            # so a shipped declaration stays reviewable without pretending it is
            # a published AOT package.
            # Presence, as enhancement_package.validate_package reads it: a null value still
            # claims the published form.
            if "published_package" in document:
                findings.append(Finding(
                    "ENHANCEMENT_PACKAGE_GAME_BYTES", path,
                    "Experimental status is unavailable in the published format"))
            continue
        for problem in enhancement_package.published_package_findings(document):
            findings.append(Finding("ENHANCEMENT_PACKAGE_GAME_BYTES", path, problem))
        if (isinstance(document, dict) and isinstance(document.get("disc_id"), str)
                and not name.startswith(document["disc_id"].lower() + "-")):
            findings.append(Finding(
                "ENHANCEMENT_PACKAGE_NAME", path, f"the file name does not start with its disc_id {document['disc_id']}"))
    return findings


def check_collisions(paths: list[str]) -> list[Finding]:
    findings: list[Finding] = []
    case_map: dict[str, list[str]] = {}
    nfc_map: dict[str, list[str]] = {}

    for p in paths:
        if any(ord(ch) < 32 and ch not in "\t\n\r" for ch in p):
            findings.append(Finding("FILENAME_CONTROL", p, "filename contains unprintable control characters"))

        if any(ch in DANGEROUS_UNICODE_CHARS for ch in p):
            findings.append(Finding("PATH_DANGEROUS_UNICODE", p, "path contains dangerous bidi override, zero-width, or BOM formatting character"))

        pure = PurePosixPath(p)
        # Windows reads a reserved base name before ANY extension as the device (NUL.tar.gz is
        # NUL), and ignores spaces before the first dot, so the base is cut at the first dot.
        base_name = pure.name.split(".", 1)[0].rstrip(" ")
        if base_name.lower() in RESERVED_WIN_NAMES:
            findings.append(Finding("FILENAME_RESERVED", p, f"filename stem uses Windows reserved device name '{base_name}'"))

        name = pure.name
        if name.endswith(" ") or name.endswith("."):
            findings.append(Finding("FILENAME_TRAILING", p, "filename ends with trailing space or dot"))

        lower_p = p.lower()
        case_map.setdefault(lower_p, []).append(p)

        nfc_p = unicodedata.normalize("NFC", p).lower()
        nfc_map.setdefault(nfc_p, []).append(p)

    for matches in case_map.values():
        if len(matches) > 1:
            findings.append(Finding("COLLISION_CASE", matches[0], f"case-insensitive collision between {matches}"))

    for matches in nfc_map.values():
        if len(matches) > 1 and matches not in case_map.values():
            findings.append(Finding("COLLISION_UNICODE", matches[0], f"Unicode normalization collision between {matches}"))

    return findings


def load_release_manifest(manifest_path: Path) -> tuple[dict[str, dict], list[Finding]]:
    """Parse a manifest file named on the command line; the parsing is load_release_manifest_bytes'."""
    if not manifest_path.is_file():
        return {}, [Finding("MANIFEST_ERROR", str(manifest_path), "release manifest file is missing or unreadable")]
    try:
        return load_release_manifest_bytes(manifest_path.read_bytes(), str(manifest_path))
    except Exception as exc:
        return {}, [Finding("MANIFEST_ERROR", str(manifest_path), f"failed to load/parse manifest: {exc}")]


def load_release_manifest_bytes(raw: bytes | None, display_path: str) -> tuple[dict[str, dict], list[Finding]]:
    """Parse a manifest blob read from the audited source (index/candidate)."""
    findings: list[Finding] = []
    manifest_entries: dict[str, dict] = {}
    if raw is None:
        return manifest_entries, [Finding("MANIFEST_ERROR", display_path, "release manifest is missing from the audited source")]
    try:
        data = json.loads(raw.decode("utf-8"))
        if not isinstance(data, dict) or "components" not in data or not isinstance(data["components"], list):
            return manifest_entries, [Finding("MANIFEST_ERROR", display_path, "manifest missing valid 'components' array")]
        for comp in data["components"]:
            if not isinstance(comp, dict):
                continue
            source_path = comp.get("source_path") or comp.get("provenance_path")
            if source_path:
                if source_path in manifest_entries:
                    findings.append(Finding("MANIFEST_DUPLICATE_PATH", source_path, f"duplicate manifest entry for path {source_path}"))
                manifest_entries[source_path] = comp
        for excluded in data.get("excluded_paths", []):
            if isinstance(excluded, str):
                source_path = excluded
                comp = {
                    "id": f"policy-exclusion:{source_path}",
                    "source_path": source_path,
                    "type": "documentation",
                    "presence": "excluded_from_public_profile",
                    "disposition": "excluded_by_publication_policy",
                    "public_scope_included": False,
                }
            elif isinstance(excluded, dict):
                source_path = excluded.get("path") or excluded.get("source_path")
                comp = {
                    "id": excluded.get("id", f"policy-exclusion:{source_path}"),
                    "source_path": source_path,
                    "type": excluded.get("type", "documentation"),
                    "presence": "excluded_from_public_profile",
                    "disposition": excluded.get("disposition", "excluded_by_publication_policy"),
                    "public_scope_included": False,
                    "comment": excluded.get("comment", ""),
                }
            else:
                continue
            if isinstance(source_path, str) and source_path and source_path not in manifest_entries:
                manifest_entries[source_path] = comp
    except (UnicodeDecodeError, json.JSONDecodeError, TypeError) as error:
        findings.append(Finding("MANIFEST_ERROR", display_path, f"failed to load/parse manifest: {error}"))
    return manifest_entries, findings


def _default_provenance(
    rel_path: str,
    manifest_comp: dict | None,
    resolution: Resolution | None = None,
) -> tuple[str, str, str, str, str, bool]:
    """Return provenance/licence *metadata* for a path.

    Publication eligibility is NOT decided here. It is decided by the canonical
    policy (``assets/public_source_profile.json``) and passed in as ``resolution``.
    This function only answers "what provenance, licence and notice apply", which
    is a notice-correctness question, not a safety-critical one.

    The historical behaviour — treating any unlisted path under ``src/`` or
    ``tools/`` as project-authored *and therefore publishable* — is exactly what
    let nine of the fifteen excluded paths through on 2026-08-11. The prefix rules
    below survive only as metadata defaults; they can no longer grant publication.

    The manifest may make a path *more* restrictive than the policy, never less.
    """
    policy_public = resolution.disposition == INCLUDED if resolution is not None else False

    if manifest_comp:
        prov = manifest_comp.get("provenance_class") or manifest_comp.get("type") or "unclassified"
        lic = manifest_comp.get("license", "unspecified")
        notice = manifest_comp.get("notice_path", "NOTICE.md")
        gen = manifest_comp.get("generated_source") or ("asset" if manifest_comp.get("type") == "asset" else "source")
        disp = manifest_comp.get("disposition", "included")
        pub = bool(manifest_comp.get("public_scope_included", True)) and policy_public
        return prov, lic, notice, gen, disp, pub

    pure = PurePosixPath(rel_path)
    ext = pure.suffix.lower()

    # Metadata-only classification below. Every branch returns ``policy_public``
    # for the publication flag: these prefixes describe what a file *is*, never
    # whether it may be published. Only the canonical policy decides that.
    if rel_path in ("NOTICE.md", "LICENSE", "README.md", "AGENTS.md", "CODE_OF_CONDUCT.md", "CONTRIBUTING.md", "DEDICATION.md", "SECURITY.md", "TODO.md"):
        return "notice_doc", "GPL-3.0-or-later", rel_path if rel_path in ("LICENSE", "NOTICE.md") else "NOTICE.md", "documentation", "included", policy_public

    if rel_path.startswith("third_party/licenses/") and rel_path.count("/") == 2:
        return "notice_doc", "BSD-3-Clause", rel_path, "documentation", "included", policy_public

    # A vendored component the release manifest does not list is not project-authored and not
    # under the project's licence: its origin and licence are recorded in the component's own
    # PROVENANCE.md manifest (AGENTS.md Section 4), which is the notice this metadata names.
    if (
        len(pure.parts) >= 3
        and pure.parts[0] == "third_party"
        and pure.parts[1] != "licenses"
    ):
        gen_kind = "documentation" if ext == ".md" else ("data" if ext in (".json", ".jsonc", ".dat") else "source")
        notice = f"third_party/{pure.parts[1]}/PROVENANCE.md"
        return "third_party_vendored", "NOASSERTION", notice, gen_kind, "included", policy_public

    if rel_path.startswith("assets/vfpu/"):
        return "ppsspp_derived", "GPL-2.0-or-later", "NOTICE.md", "data", "included", policy_public

    if rel_path.startswith("."):
        return "project_authored", "GPL-2.0-or-later", "NOTICE.md", "configuration", "included", policy_public

    # android/ is the Android host target (#360): Gradle, NDK, Java and manifest
    # sources of the same project, admitted like any other path. ios/ is the iOS host
    # target in the same way (CMake, C, the app's Info.plist template).
    if rel_path.startswith(("src/", "tools/", "mk/", "assets/", "tests/fixtures/", "docs/", "android/", "ios/")) or ext in SOURCE_EXTENSIONS or ext in (".md", ".txt", ".json", ".jsonc", ".yml", ".yaml", ".toml", ".ps1", ".glsl") or rel_path in ("Makefile", "pyproject.toml", "nk.ps1"):
        gen_kind = "documentation" if (rel_path.startswith("docs/") or ext == ".md") else ("data" if ext in (".json", ".jsonc", ".dat") else ("script" if ext in (".ps1", ".sh") else "source"))
        return "project_authored", "GPL-2.0-or-later", "NOTICE.md", gen_kind, "included", policy_public

    if rel_path.startswith("font/"):
        return "unresolved", "Unresolved", "THIRD_PARTY_LICENSES/PPSSPP_FONTS.txt", "asset", "optional_excluded_if_unverified", False

    return "unclassified", "unspecified", "NOTICE.md", "source", "unclassified", False


def _export_staleness_findings(
    policy: Policy, export_path: Path | None, repo_root: Path, document: dict | None = None
) -> list[Finding]:
    """The generated export must describe the *current* policy decision.

    ``PUBLIC_EXPORT.json`` is generated evidence, not policy. If the policy has
    changed since the export was produced, the export describes a decision nobody
    made and must not be trusted.

    Two committed shapes are accepted.  A control that declares
    ``policy_sha256`` is held to it exactly as before.  A control may instead
    omit it: the digest is that of the policy blob itself, recomputed here as
    ``policy.digest``, and committing it makes every two profile-changing pull
    requests conflict.  Such a control must name ``policy_sha256`` in its
    ``tree_derived_fields`` and still carries every field the policy decides:
    the profile, its version and the exclusion globs are compared with the
    policy below, and ``excluded_paths`` by the export-exclusion check, so a
    control that a policy change would rewrite is still stale.  The exact
    ``tree_derived_fields`` list is the attestation verifier's to check.  The policy bytes themselves are bound to the
    externally trusted policy by ``POLICY_SOURCE_MISMATCH``.
    """
    resolved = export_path or (repo_root / "PUBLIC_EXPORT.json")
    if document is None:
        if not resolved.is_file():
            return [Finding("POLICY_EXPORT_MISSING", str(resolved),
                            "generated publication export is missing; cannot confirm it matches the policy")]
        try:
            document = json.loads(resolved.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as error:
            return [Finding("POLICY_EXPORT_UNREADABLE", str(resolved), f"cannot parse generated export: {error}")]

    findings: list[Finding] = []
    # The shape is chosen by key presence: an empty, null or non-string digest is
    # a declared digest that does not match, never an omitted one.
    digest_key = next((key for key in ("policy_sha256", "profile_sha256") if key in document), None)
    if digest_key is not None:
        recorded = document[digest_key]
        if recorded != policy.digest:
            shown = f"{recorded[:16]}..." if isinstance(recorded, str) and recorded else repr(recorded)
            findings.append(Finding(
                "POLICY_EXPORT_STALE", str(resolved),
                f"generated export was produced against policy digest {shown} but the current "
                f"policy digest is {policy.digest[:16]}...; regenerate the export and re-audit"))
        if document.get("profile") not in (None, policy.name):
            findings.append(Finding("POLICY_EXPORT_STALE", str(resolved),
                                    f"generated export names profile {document.get('profile')!r}, "
                                    f"policy is {policy.name!r}"))
        return findings
    derived = document.get("tree_derived_fields")
    if not isinstance(derived, list) or "policy_sha256" not in derived:
        findings.append(Finding(
            "POLICY_EXPORT_STALE", str(resolved),
            "generated export omits the policy digest but its tree_derived_fields does not name "
            "policy_sha256; regenerate the export and re-audit"))
    expected = {
        "profile": policy.name,
        "policy_version": policy.profile_version,
        "excluded_globs": sorted(policy.exclude_globs),
    }
    for field, value in expected.items():
        if field not in document:
            findings.append(Finding(
                "POLICY_EXPORT_STALE", str(resolved),
                f"generated export records neither a policy digest nor the policy-decided field {field!r}; "
                "regenerate the export and re-audit"))
            continue
        recorded_value = document[field]
        if isinstance(recorded_value, list):
            if not all(isinstance(item, str) for item in recorded_value):
                findings.append(Finding(
                    "POLICY_EXPORT_STALE", str(resolved),
                    f"generated export field {field!r} is not a list of strings; regenerate the export and re-audit"))
                continue
            recorded_value = sorted(recorded_value)
        if recorded_value != value:
            findings.append(Finding(
                "POLICY_EXPORT_STALE", str(resolved),
                f"generated export field {field!r} differs from the current policy "
                f"{policy.name!r} (digest {policy.digest[:16]}...); regenerate the export and re-audit"))
    return findings


def _load_json_document(raw: bytes | None, display_path: str) -> tuple[dict | None, list[Finding]]:
    if raw is None:
        return None, [Finding("CONTROL_MISSING", display_path, "required control file is absent from the audited source")]
    try:
        document = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        return None, [Finding("CONTROL_UNREADABLE", display_path, f"cannot parse audited control file: {error}")]
    if not isinstance(document, dict):
        return None, [Finding("CONTROL_UNREADABLE", display_path, "audited control file must contain a JSON object")]
    return document, []


def _source_control_bytes(
    rel_path: str,
    entries: list[GitEntry],
    content_map: dict[str, tuple[bytes | None, str | None]],
    content_source: str,
    repo_root: Path,
) -> tuple[bytes | None, str | None]:
    """Read a control blob from the same source as the audited file set."""
    if content_source in (CONTENT_INDEX, CONTENT_WORKTREE):
        if content_source == CONTENT_INDEX:
            return content_map.get(rel_path, (None, "control path is not present in the index"))
        path = repo_root / rel_path
        try:
            return path.read_bytes(), None
        except OSError as error:
            return None, str(error)
    if content_source == CONTENT_CANDIDATE:
        path = repo_root / rel_path
        try:
            return path.read_bytes(), None
        except OSError as error:
            return None, str(error)
    # CONTENT_COMMITTED is materialized by the CLI into a temporary directory;
    # the normal source-reader then follows the candidate path here.
    path = repo_root / rel_path
    try:
        return path.read_bytes(), None
    except OSError as error:
        return None, str(error)


def _expected_audited_ledger(audited: bytes, trusted_raw: bytes, trusted_document: dict) -> bytes:
    """The bytes an audited ledger must have to match the trusted copy, line endings normalized.

    A committed claims-only ledger (#1673) matches the claims form of the hashed trusted copy;
    a hashed audited ledger matches the trusted bytes themselves.
    """
    try:
        audited_document = json.loads(audited.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError):
        audited_document = None
    if is_claims_ledger(audited_document):
        returned: bytes = claims_ledger_bytes(trusted_document)
        return returned
    return trusted_raw.replace(b"\r\n", b"\n")


def _provenance_ledger_findings(
    policy: Policy,
    entries: list[GitEntry],
    content_map: dict[str, tuple[bytes | None, str | None]],
    content_source: str,
    repo_root: Path,
    trusted_ledger_path: Path | None,
    self_consistency: bool = False,
    lineage_exceptions: dict[str, dict[str, str | int]] | None = None,
) -> list[Finding]:
    """Require explicit, externally trusted provenance for every included path.

    The candidate's own checked-in ledger is evidence, never an authorization
    source.  With ``--provenance-ledger`` the audited ledger is compared against
    an externally trusted copy; any divergence fails, so a candidate cannot
    self-authorize by naming a plausible detailed-ledger record that is not in
    the trusted release evidence.

    Without an externally trusted ledger the audit cannot verify attestation
    claims (the candidate's own ledger would be a self-referential trust
    anchor), so it reports ``PROVENANCE_UNVERIFIED`` and fails rather than
    passing on the candidate's own bytes.  The explicit ``self_consistency``
    scope keeps the developer tripwire useful: coverage, resolution, and
    content hashes are still enforced against the audited ledger itself, but
    the audit makes no attestation claim and says so.

    The committed ledger carries claims only (#1673, schema 2). Such a ledger
    binds no bytes, so the self-consistency scope checks its coverage and claims
    and makes no content check: content is bound by the hosted attestation,
    which regenerates every hash from the trusted authority, and by a release's
    ``--provenance-ledger``.  That trusted copy must be the hashed generation
    (``PROVENANCE_LEDGER_UNHASHED`` otherwise); a claims-only audited ledger is
    compared with its claims form, and every included path's bytes are checked
    against the trusted hashes.  A hashed ledger with an entry that has no hash
    is refused (``PROVENANCE_CONTENT_UNHASHED``) rather than skipped.
    """
    findings: list[Finding] = []
    if trusted_ledger_path is not None:
        try:
            trusted_raw = trusted_ledger_path.read_bytes()
            trusted_document = json.loads(trusted_raw.decode("utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
            return [Finding("PROVENANCE_LEDGER_UNREADABLE", str(trusted_ledger_path), str(error))]
        anchor_label = str(trusted_ledger_path)
    else:
        audited_raw, audited_error = _source_control_bytes(
            PROVENANCE_LEDGER_REL, entries, content_map, content_source, repo_root
        )
        if audited_error or audited_raw is None:
            findings.append(Finding(
                "PROVENANCE_LEDGER_MISSING", PROVENANCE_LEDGER_REL,
                audited_error or "missing",
            ))
            return findings
        trusted_raw = audited_raw
        try:
            trusted_document = json.loads(trusted_raw.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as error:
            findings.append(Finding("PROVENANCE_LEDGER_UNREADABLE", PROVENANCE_LEDGER_REL, str(error)))
            return findings
        anchor_label = PROVENANCE_LEDGER_REL
        if not self_consistency:
            findings.append(Finding(
                "PROVENANCE_UNVERIFIED", PROVENANCE_LEDGER_REL,
                "no externally trusted provenance ledger supplied via --provenance-ledger; the candidate's "
                "own ledger cannot attest its own provenance, so attestation claims are unverified and the "
                "audit cannot clear them (the release flow must supply the trusted ledger)",
            ))
    if not isinstance(trusted_document, dict) or not isinstance(trusted_document.get("entries"), list):
        return [Finding("PROVENANCE_LEDGER_UNREADABLE", anchor_label, "trusted ledger has no entries array")]
    # A claims-only anchor binds no content. It is acceptable only as the audited
    # ledger itself under the self-consistency scope; an external trusted copy must
    # carry the hashes the release checks every published file against.
    anchor_binds_content = not is_claims_ledger(trusted_document)
    if trusted_ledger_path is not None and not anchor_binds_content:
        return findings + [Finding(
            "PROVENANCE_LEDGER_UNHASHED", anchor_label,
            "the externally trusted ledger is a claims-only ledger and binds no content; pass the "
            "hashed generation (the verifier writes it as public_provenance_ledger.hashed.json)",
        )]

    trusted_by_path: dict[str, dict] = {}
    for record in trusted_document["entries"]:
        if not isinstance(record, dict) or not isinstance(record.get("path"), str):
            findings.append(Finding("PROVENANCE_LEDGER_INVALID", anchor_label, "ledger contains malformed entry"))
            continue
        path = record["path"]
        if path in trusted_by_path:
            findings.append(Finding("PROVENANCE_LEDGER_INVALID", path, "duplicate trusted provenance record"))
        trusted_by_path[path] = record
        if not anchor_binds_content and "sha256" in record:
            findings.append(Finding(
                "PROVENANCE_LEDGER_INVALID", path,
                "a claims-only ledger carries a content hash; a half-converted ledger is neither form",
            ))
        if record.get("classification") not in PROVENANCE_CLASSES:
            findings.append(Finding("PROVENANCE_LEDGER_INVALID", path, "unsupported provenance classification"))
        if not isinstance(record.get("evidence"), dict) or not record["evidence"]:
            findings.append(Finding("PROVENANCE_MISSING", path, "record has no explicit provenance evidence"))

    audited_ledger, read_error = _source_control_bytes(
        PROVENANCE_LEDGER_REL, entries, content_map, content_source, repo_root
    )
    if trusted_ledger_path is not None:
        if read_error or audited_ledger is None:
            findings.append(Finding("PROVENANCE_LEDGER_MISSING", PROVENANCE_LEDGER_REL, read_error or "missing"))
        elif audited_ledger.replace(b"\r\n", b"\n") != _expected_audited_ledger(
            audited_ledger, trusted_raw, trusted_document,
        ):
            findings.append(Finding(
                "PROVENANCE_LEDGER_MISMATCH", PROVENANCE_LEDGER_REL,
                "audited ledger differs from the externally trusted ledger; candidate content cannot self-authorize provenance",
            ))

    entry_by_path = {entry.path: entry for entry in entries}
    record_phrase = "externally trusted provenance record" if trusted_ledger_path is not None else "provenance record"
    active_lineage_exceptions = (
        lineage_exceptions if lineage_exceptions is not None else LINEAGE_CONTRADICTION_EXCEPTIONS
    )
    matched_lineage_exceptions: set[str] = set()

    for path in sorted(policy.include_paths):
        if path not in entry_by_path:
            continue
        record = trusted_by_path.get(path)
        if record is None:
            findings.append(Finding(
                "PROVENANCE_MISSING", path,
                "included substantive path has no explicit trusted provenance record",
            ))
            continue
        if record.get("classification") == "unresolved":
            findings.append(Finding("PROVENANCE_UNRESOLVED", path, "trusted provenance record is explicitly unresolved"))
        raw, read_error = _source_control_bytes(path, entries, content_map, content_source, repo_root)
        expected = record.get("sha256")
        content_checked = anchor_binds_content and path not in (PROVENANCE_LEDGER_REL, "PUBLIC_EXPORT.json")
        if path not in (PROVENANCE_LEDGER_REL, "PUBLIC_EXPORT.json") and (raw is None or read_error):
            findings.append(Finding("PROVENANCE_CONTENT_UNREADABLE", path, read_error or "missing audited bytes"))
        elif content_checked and not expected:
            findings.append(Finding(
                "PROVENANCE_CONTENT_UNHASHED", path,
                f"the {record_phrase} is in the hashed form but carries no hash for this path",
            ))
        elif content_checked and raw is not None and hashlib.sha256(raw).hexdigest() != expected:
            findings.append(Finding(
                "PROVENANCE_CONTENT_MISMATCH", path,
                f"audited bytes differ from the hash in the {record_phrase}",
            ))
        pure = PurePosixPath(path)
        if raw is not None and (
            pure.suffix.lower() in SPDX_PROVENANCE_SOURCE_EXTENSIONS
            or pure.name in SPDX_PROVENANCE_SOURCE_NAMES
        ):
            findings.extend(_spdx_provenance_findings(path, record, raw))
            lineage_findings, was_contradiction = _lineage_contradiction_findings(
                path, record, raw, exceptions=active_lineage_exceptions
            )
            findings.extend(lineage_findings)
            if was_contradiction:
                matched_lineage_exceptions.add(path)

    findings.extend(_stale_lineage_exception_findings(
        active_lineage_exceptions,
        matched_lineage_exceptions,
        entry_by_path=entry_by_path,
        policy_include_paths=set(policy.include_paths),
        is_custom_exceptions=(lineage_exceptions is not None),
    ))
    return findings


def _trusted_control_match_findings(
    rel_path: str,
    trusted_path: Path,
    entries: list[GitEntry],
    content_map: dict[str, tuple[bytes | None, str | None]],
    content_source: str,
    repo_root: Path,
    code: str,
) -> list[Finding]:
    """Ensure a candidate cannot substitute a control artifact from its tree."""
    try:
        trusted = trusted_path.read_bytes()
    except OSError as error:
        return [Finding("CONTROL_TRUST_UNREADABLE", str(trusted_path), str(error))]
    actual, read_error = _source_control_bytes(rel_path, entries, content_map, content_source, repo_root)
    if actual is None or read_error:
        return [Finding("CONTROL_MISSING", rel_path, read_error or "control file is missing from audited source")]
    if actual != trusted:
        return [Finding(code, rel_path, "audited control bytes differ from the externally trusted release control")]
    return []


def _export_content_findings(
    policy: Policy,
    export_document: dict | None,
    entries: list[GitEntry],
    content_map: dict[str, tuple[bytes | None, str | None]],
    content_source: str,
    repo_root: Path,
) -> list[Finding]:
    """Check export claims against the exact bytes read by this audit."""
    if export_document is None:
        return [Finding("POLICY_EXPORT_UNREADABLE", "PUBLIC_EXPORT.json", "generated export is missing from the audited source")]
    findings: list[Finding] = []
    included_all = [e for e in entries if policy.resolve(e.path).disposition == INCLUDED]
    included = [e for e in included_all if e.path != "PUBLIC_EXPORT.json"]
    # The generator's own digest over the bytes this audit read: one implementation, not two.
    audited_files: list[tuple[str, bytes]] = []
    for entry in included:
        raw, error = _source_control_bytes(entry.path, entries, content_map, content_source, repo_root)
        if raw is None or error:
            continue
        audited_files.append((entry.path, raw))
    included_digest = export_content_digest(audited_files)
    # The tree-derived fields are optional in the committed control: they are
    # recomputed HERE from the exact bytes this audit read, which is the only
    # value that can be trusted, and leaving them out keeps every unrelated merge
    # from rewriting the same line.  A declared value is still checked
    # against this recomputation, so a stale or forged one is still refused --
    # absence removes a conflict, not a check.
    recorded = export_document.get("included_content_sha256")
    if recorded is not None and recorded != included_digest:
        findings.append(Finding("POLICY_EXPORT_STALE", "PUBLIC_EXPORT.json", "included-content digest does not match the audited bytes"))
    recorded_included = export_document.get("included_file_count", export_document.get("exported_file_count"))
    if recorded_included is not None and recorded_included != len(included_all):
        findings.append(Finding("POLICY_EXPORT_STALE", "PUBLIC_EXPORT.json", "included-file count does not match the audited source"))
    recorded_tracked = export_document.get("tracked_file_count")
    if recorded_tracked is not None and recorded_tracked != len(entries):
        findings.append(Finding("POLICY_EXPORT_STALE", "PUBLIC_EXPORT.json", "tracked-file count does not match the audited source"))
    expected_excluded = sorted(policy.exclude_paths)
    if sorted(export_document.get("excluded_paths", [])) != expected_excluded:
        findings.append(Finding("POLICY_EXPORT_STALE", "PUBLIC_EXPORT.json", "complete exclusion disposition differs from the canonical policy"))
    # The export records the digest of the ledger blob it was generated with.
    # The ledger blob is read from the same audited source, so this catches a
    # ledger edit that was never followed by a regeneration (and vice versa),
    # independently of the included-content digest above.  A candidate that
    # edits its checked-in ledger must regenerate the export against that exact
    # blob; the recorded digest is the release process's pin of the ledger it
    # attested against.
    ledger_raw, ledger_error = _source_control_bytes(
        PROVENANCE_LEDGER_REL, entries, content_map, content_source, repo_root
    )
    recorded_ledger = export_document.get("provenance_ledger_sha256")
    if recorded_ledger and ledger_raw is not None and ledger_error is None:
        if hashlib.sha256(ledger_raw).hexdigest() != recorded_ledger:
            findings.append(Finding(
                "POLICY_EXPORT_STALE", "PUBLIC_EXPORT.json",
                "export records a provenance-ledger digest that does not match the audited ledger bytes",
            ))
    return findings


def _tree_binding_findings(
    expected_tree_sha: str | None, repo_root: Path, content_source: str, committed_tree_ref: str | None = None,
    tree_repo_root: Path | None = None,
) -> list[Finding]:
    """Bind the result to the exact Git tree whose blobs were read.

    Index mode reads the staged index, so ``git write-tree`` is authoritative.
    ``HEAD^{tree}`` is deliberately not consulted: a staged publication may
    differ from the last commit. Worktree and materialized-candidate bytes have
    no tree identity unless the release process constructs one explicitly, so
    claiming a binding for either mode is rejected.
    """
    if not expected_tree_sha:
        return []
    if content_source == CONTENT_CANDIDATE:
        return [Finding("POLICY_TREE_UNBINDABLE", "<candidate-root>",
                        "--expect-tree requires a Git tree; a materialized candidate directory has none")]
    if content_source == CONTENT_WORKTREE:
        return [Finding(
            "POLICY_TREE_UNBINDABLE", str(repo_root),
            "--expect-tree cannot bind a --worktree audit because disk bytes do not have a Git tree identity; "
            "stage the exact bytes or use --committed-tree",
        )]
    if content_source == CONTENT_COMMITTED:
        if not committed_tree_ref:
            return [Finding("POLICY_TREE_UNBINDABLE", str(repo_root), "committed-tree audit has no tree reference")]
        try:
            actual = _git_output(
                ["rev-parse", "--verify", "--end-of-options", f"{committed_tree_ref}^{{tree}}"], tree_repo_root or repo_root
            ).strip()
        except RuntimeError as error:
            return [Finding("POLICY_TREE_UNBINDABLE", str(repo_root), str(error))]
        if actual != expected_tree_sha:
            return [Finding(
                "POLICY_TREE_MISMATCH", str(repo_root),
                f"audited committed tree {actual} does not match the tree proposed for publication {expected_tree_sha}",
            )]
        return []
    try:
        actual = _git_output(["write-tree"], repo_root).strip()
    except RuntimeError as error:
        return [Finding("POLICY_TREE_UNBINDABLE", str(repo_root), str(error))]
    if actual != expected_tree_sha:
        return [Finding("POLICY_TREE_MISMATCH", str(repo_root),
                        f"audited tree {actual} does not match the tree proposed for publication "
                        f"{expected_tree_sha}")]
    return []


def _untracked_tree_binding_findings(
    entries: list[GitEntry], expected_tree_sha: str | None, content_source: str
) -> list[Finding]:
    """Reject index bindings that also read bytes outside the index.

    ``git write-tree`` cannot represent an untracked file.  If the caller asks
    the default (non-``--tracked-only``) audit to bind to a tree, silently
    ignoring that file would make the attestation incomplete.
    """
    if not expected_tree_sha or content_source != CONTENT_INDEX:
        return []
    untracked = sorted(entry.path for entry in entries if not entry.sha)
    if not untracked:
        return []
    return [Finding(
        "POLICY_TREE_UNBINDABLE", untracked[0],
        f"index binding cannot include {len(untracked)} untracked path(s); stage the exact candidate first",
    )]


def _policy_manifest_findings(policy: Policy, manifest_map: dict[str, dict]) -> list[Finding]:
    """Reconcile the release manifest against the canonical policy.

    Two directions matter:

    * every explicitly excluded path must have a manifest component recording
      *why* it is excluded — this is what was missing for ``pgd.h``, ``pgf.h`` and
      the seven ``tools/pgd_*`` files on 2026-08-11; and
    * no manifest component may claim public scope for a path the policy excludes.
    """
    findings: list[Finding] = []
    for path in sorted(policy.exclude_paths):
        component = manifest_map.get(path)
        if component is None:
            findings.append(Finding(
                "POLICY_MANIFEST_MISSING", path,
                "path is excluded by the canonical policy but has no release-manifest component "
                "recording its provenance and exclusion rationale"))
            continue
        if component.get("public_scope_included", True) is not False:
            findings.append(Finding(
                "POLICY_MANIFEST_CONFLICT", path,
                "release manifest does not mark this policy-excluded path as "
                "public_scope_included=false"))
    for path, component in sorted(manifest_map.items()):
        resolution = policy.resolve(path)
        if resolution.is_excluded and component.get("public_scope_included", True) is True:
            findings.append(Finding(
                "POLICY_MANIFEST_CONFLICT", path,
                f"release manifest claims public scope for a path the policy excludes "
                f"({resolution.rule})"))
    return findings


def _resolve_content_source(content_source: str, is_candidate_root: bool) -> str:
    """Reconcile the explicit content source with the older is_candidate_root flag.

    `is_candidate_root` predates the three-way selector and existing callers still pass
    it on its own, so it keeps winning: a materialized export has no index to read.
    """
    if is_candidate_root:
        return CONTENT_CANDIDATE
    if content_source not in (CONTENT_INDEX, CONTENT_WORKTREE, CONTENT_CANDIDATE, CONTENT_COMMITTED):
        raise ValueError(f"unknown content source: {content_source!r}")
    return content_source


def audit_entries_with_semantics(
    entries: list[GitEntry],
    manifest_path: Path | None = None,
    public_scope: bool = False,
    secret_scan_report: Path | None = None,
    repo_root: Path = ROOT,
    exhaustive: bool = False,
    is_candidate_root: bool = False,
    content_source: str = CONTENT_INDEX,
    policy_path: Path | None = None,
    export_path: Path | None = None,
    expected_tree_sha: str | None = None,
    provenance_ledger_path: Path | None = None,
    trusted_manifest_path: Path | None = None,
    committed_tree_ref: str | None = None,
    tree_repo_root: Path | None = None,
    provenance_self_consistency: bool = False,
    extra_private_roots: list[str] | None = None,
    trusted_waiver_base: TrustedWaiverBase | None = None,
    ledger_accepted: list[Finding] | None = None,
) -> tuple[list[Finding], list[FileSemantics]]:
    """The findings and the semantics of every entry.

    ``ledger_accepted`` receives a note for each binary that passes only because the trusted ledger
    admits its bytes.
    """

    content_source = _resolve_content_source(content_source, is_candidate_root)
    findings: list[Finding] = []
    semantics_list: list[FileSemantics] = []
    paths = [e.path for e in entries]

    all_private_root_patterns: list[re.Pattern[str]] = []
    raw_roots: list[str] = []
    raw_env = os.environ.get("PUBLISH_AUDIT_PRIVATE_ROOTS", "").strip()
    if raw_env:
        for part in re.split(r"[;\n,]+", raw_env):
            root = part.strip()
            if root:
                raw_roots.append(root)
    if extra_private_roots:
        for root in extra_private_roots:
            root = root.strip()
            if root:
                raw_roots.append(root)

    for r in raw_roots:
        for variant in _private_root_spellings(r):
            all_private_root_patterns.append(
                re.compile(re.escape(variant) + r"(?![A-Za-z0-9_.\-])", re.IGNORECASE)
            )

    # ---- canonical publication policy -------------------------------------
    # The policy is loaded first and its failures are unconditional. An auditor
    # that cannot read or validate its own policy must never report success, and
    # policy findings are never gated behind --public-scope: an excluded path in
    # the tree is a failure in every mode.
    policy: Policy | None = None
    resolved_policy_path = policy_path or default_policy_path()
    try:
        policy = load_policy(resolved_policy_path)
    except PolicyError as error:
        findings.append(Finding("POLICY_UNREADABLE", str(resolved_policy_path), str(error)))

    # The canonical public-safe profile requires the full control set, and so
    # does any policy that declares the control paths: the profile's own name is
    # candidate-controlled, so renaming it must not switch the control checks
    # off. A materialized candidate whose policy declares the control paths is
    # strict even for a selected-file audit; this keeps the hermetic fail-closed
    # tests meaningful without making selected-file helper calls pretend to be
    # release audits.
    control_paths = {"PUBLIC_EXPORT.json", "assets/public_source_profile.json", PROVENANCE_LEDGER_REL}
    controls_declared = policy is not None and control_paths.issubset(set(policy.include_paths))
    strict_controls = (
        policy is not None
        and (
            (
                (policy.name == "public-safe-v1" or controls_declared)
                and (exhaustive or bool(control_paths.intersection(paths)))
            )
            or (is_candidate_root and controls_declared)
        )
    )
    if policy is not None:
        for message in policy.tool_compatibility_errors(TOOL_VERSION):
            findings.append(Finding("POLICY_VERSION_UNSUPPORTED", str(resolved_policy_path), message))

    # Tree identity is a binding property of the byte source, not of policy
    # parsing. Even a malformed/missing policy must not suppress a tree mismatch.
    findings.extend(_tree_binding_findings(
        expected_tree_sha, repo_root, content_source,
        committed_tree_ref=committed_tree_ref, tree_repo_root=tree_repo_root,
    ))
    findings.extend(_untracked_tree_binding_findings(entries, expected_tree_sha, content_source))

    # An index audit publishes the staged tree: a file kept on disk after `git rm --cached` is not
    # in it, and a whole-tree check that read the disk would pass bytes the commit does not hold.
    index_view = _IndexView(repo_root, entries) if content_source == CONTENT_INDEX else None
    for required in REQUIRED_PATHS:
        if index_view is not None:
            present = index_view.is_file(required)
        else:
            present = (repo_root / required).is_file()
        if not present:
            findings.append(Finding("REQUIRED", required, "required publication file is missing"))

    findings.extend(check_collisions(paths))

    if secret_scan_report:
        findings.extend(parse_secret_scan_report(secret_scan_report))

    content_map: dict[str, tuple[bytes | None, str | None]] = {}
    if content_source == CONTENT_INDEX:
        content_map = read_indexed_blobs_batch(entries, repo_root)
        if index_view is not None:
            index_view.content_map = content_map
    elif content_source == CONTENT_WORKTREE:
        content_map = read_worktree_blobs(entries, repo_root)
    elif content_source in (CONTENT_CANDIDATE, CONTENT_COMMITTED):
        # Candidate and committed audits read materialized filesystem bytes in
        # the per-entry loop below. Populate the same map here so text hygiene
        # runs against every content source, not only Git-backed modes.
        for entry in entries:
            content_map[entry.path] = read_candidate_file(entry, repo_root)

    manifest_map: dict[str, dict] = {}
    if manifest_path:
        canonical_manifest = False
        try:
            canonical_manifest = manifest_path.resolve() == (repo_root / "assets" / "release_manifest.json").resolve()
        except OSError:
            canonical_manifest = manifest_path.as_posix().endswith("assets/release_manifest.json")
        if canonical_manifest:
            manifest_raw, manifest_error = _source_control_bytes(
                "assets/release_manifest.json", entries, content_map, content_source, repo_root
            )
            manifest_map, manifest_findings = load_release_manifest_bytes(
                manifest_raw, "assets/release_manifest.json"
            )
            if manifest_error:
                manifest_findings.append(Finding("MANIFEST_ERROR", "assets/release_manifest.json", manifest_error))
        else:
            manifest_map, manifest_findings = load_release_manifest(manifest_path)
        findings.extend(manifest_findings)
        if policy is not None:
            findings.extend(_policy_manifest_findings(policy, manifest_map))

    findings.extend(check_text_hygiene(content_map))
    findings.extend(check_enhancement_packages(content_map))

    lfs_patterns, lfs_attribute_findings = _read_git_lfs_attributes(
        repo_root, entries=entries, content_map=content_map, content_source=content_source,
    )
    findings.extend(lfs_attribute_findings)

    # Check for orphan manifest paths
    entry_path_set = set(paths)
    for m_path, comp in manifest_map.items():
        comp_type = comp.get("type", "")
        presence = comp.get("presence", "")
        # A path the canonical policy excludes is *expected* to be absent from any
        # tree the auditor reads -- that is the whole point of excluding it. Its
        # absence is compliance, not an orphan, and that is true in every mode.
        # The skip therefore applies in a default run too, not only under
        # --public-scope, so the four excluded fonts are not reported as orphans
        # purely for obeying the policy.
        if policy is not None and policy.resolve(m_path).is_excluded:
            continue
        # Components declared as excluded from the public scope are expected to
        # be absent from a public-scope candidate; their absence is not an
        # orphan. Outside a public-scope audit the declaration is still
        # honored as a disposition, not as permission to be missing.
        if public_scope and comp.get("public_scope_included", True) is False:
            continue
        if comp_type not in ("source_lineage", "library") and presence not in ("notice_lineage", "optional_local_or_external"):
            if m_path not in entry_path_set:
                findings.append(Finding("MANIFEST_ORPHAN_PATH", m_path, "manifest path not found in candidate repository tree"))

    finding_map: dict[str, list[Finding]] = {}

    if policy is not None and strict_controls:
        # Control artifacts are read from the same source as the audited paths.
        # The policy itself remains loaded from the externally trusted path.
        export_raw, export_error = _source_control_bytes(
            "PUBLIC_EXPORT.json", entries, content_map, content_source, repo_root
        )
        export_document, export_findings = _load_json_document(export_raw, "PUBLIC_EXPORT.json")
        findings.extend(export_findings)
        if export_error and export_raw is not None:
            findings.append(Finding("POLICY_EXPORT_UNREADABLE", "PUBLIC_EXPORT.json", export_error))
        findings.extend(_export_staleness_findings(policy, export_path, repo_root, document=export_document))
        findings.extend(_export_content_findings(
            policy, export_document, entries, content_map, content_source, repo_root
        ))
        findings.extend(_trusted_control_match_findings(
            "assets/public_source_profile.json", resolved_policy_path,
            entries, content_map, content_source, repo_root, "POLICY_SOURCE_MISMATCH"
        ))
        if trusted_manifest_path is not None:
            findings.extend(_trusted_control_match_findings(
                "assets/release_manifest.json", trusted_manifest_path,
                entries, content_map, content_source, repo_root, "MANIFEST_SOURCE_MISMATCH"
            ))
        findings.extend(_provenance_ledger_findings(
            policy, entries, content_map, content_source, repo_root, provenance_ledger_path,
            self_consistency=provenance_self_consistency,
        ))

    for entry in entries:
        rel = entry.path
        entry_findings: list[Finding] = []

        raw_bytes, read_err = content_map.get(rel, (None, "file missing or unreadable"))

        if read_err and entry.kind not in ("symlink", "gitlink"):
            f = Finding("UNREADABLE", rel, read_err)
            entry_findings.append(f)

        size = len(raw_bytes) if raw_bytes is not None else 0
        sha256 = hashlib.sha256(raw_bytes).hexdigest() if raw_bytes is not None else ""

        manifest_comp = manifest_map.get(rel)

        # Canonical policy decides publication eligibility. These two findings are
        # unconditional: an excluded or unclassified path is a failure in every
        # mode, not only under --public-scope. Gating them behind a flag is how the
        # default pre-commit run reported OK on a tree containing all fifteen
        # excluded paths.
        resolution = policy.resolve(rel) if policy is not None else None
        if resolution is not None:
            if resolution.is_excluded:
                detail = f"path is excluded by the canonical publication policy ({resolution.rule})"
                if resolution.rationale:
                    detail += f": {resolution.rationale}"
                entry_findings.append(Finding("POLICY_EXCLUDED_PRESENT", rel, detail))
            elif resolution.is_unclassified:
                entry_findings.append(Finding(
                    "POLICY_UNCLASSIFIED", rel,
                    "path has no explicit disposition in the canonical publication policy; "
                    "unknown paths are rejected. Add it to include_paths only as a reviewed "
                    "publication decision, or to exclude_paths with a rationale."))

        prov, lic, notice, gen, disp, pub_scope = _default_provenance(rel, manifest_comp, resolution)

        if public_scope and pub_scope is False:
            f = Finding("UNRESOLVED_PUBLIC", rel, "unresolved asset must be excluded from candidate public tree scope")
            entry_findings.append(f)

        # A binary waiver approves the bytes it pins, not the path. When it does not cover
        # the audited bytes, each finding it would have waived stands, and one more finding
        # says why the waiver was refused.
        waiver_claimed = disp in BINARY_WAIVER_DISPOSITIONS
        waiver_refusal = (
            _binary_waiver_refusal(rel, disp, manifest_comp, sha256, trusted_waiver_base)
            if waiver_claimed else None
        )
        if (
            waiver_refusal is None
            and waiver_claimed
            and trusted_waiver_base is not None
            and trusted_waiver_base.before_admission
            and not trusted_waiver_base.holds(rel)
        ):
            # A pin in the tree under audit is the branch's own claim: before admission it lets
            # through only a clean screenshot (#5111), and nothing when there is no base to hold
            # it to.
            pending_refusal = (
                f"no merge base to hold this binary waiver to ({trusted_waiver_base.unavailable}); "
                "fetch origin/main and run the hook again"
                if trusted_waiver_base.unavailable else pending_binary_refusal(rel, raw_bytes)
            )
            if pending_refusal is not None and _ledger_admits(entry, sha256, content_source, trusted_waiver_base):
                pending_refusal = None
                if ledger_accepted is not None:
                    ledger_accepted.append(Finding(
                        "BINARY_ADMITTED", rel, f"the trusted ledger admits exactly these bytes (sha256 {sha256})"))
            if pending_refusal is not None:
                waiver_refusal = ("BINARY_NOT_ADMITTED", pending_refusal)
        # A matching working file cannot vouch for different bytes staged for the commit.
        if (
            content_source == CONTENT_WORKTREE and waiver_refusal is None
            and trusted_waiver_base is not None and trusted_waiver_base.before_admission
            and rel in trusted_waiver_base.blob_ids
            and entry.sha != trusted_waiver_base.blob_ids[rel]
        ):
            entry_findings.append(Finding("APPROVED_BINARY_CHANGED", rel,
                                          "the staged bytes differ from the approved binary"))
        waiver_holds = waiver_claimed and waiver_refusal is None
        waiver_refused_a_finding = False

        reason = _forbidden_path(rel)
        if reason and _waives_extension_rule(reason, disp):
            if waiver_holds:
                reason = None
            else:
                waiver_refused_a_finding = True
        if reason:
            f = Finding("PATH", rel, reason)
            entry_findings.append(f)

        path = repo_root / rel

        # An index audit now reads the indexed blob even when the worktree copy
        # has become a link, so the divergence itself is reported here rather
        # than silently changing which bytes were scanned.
        if (
            content_source == CONTENT_INDEX
            and entry.kind != "symlink"
            and entry.working_mode == "120000"
        ):
            entry_findings.append(Finding(
                "WORKTREE_LINK", rel,
                "tracked regular file is a filesystem link, or lies below one, in the "
                "working tree; the audit read the indexed blob",
            ))

        # Check symlink. The target text is only in raw_bytes when the bytes
        # being audited are a link's: an index entry whose own mode is 120000,
        # or a worktree/candidate read of a link. For an index audit of a
        # tracked regular file shadowed by a link, raw_bytes is now the staged
        # file content, which must not be reinterpreted as a target.
        link_bytes_are_target = (
            entry.kind == "symlink"
            or (content_source != CONTENT_INDEX and entry.working_mode == "120000")
        )
        if link_bytes_are_target:
            try:
                target_str = raw_bytes.decode("utf-8") if raw_bytes else ""
                target_pure = PurePosixPath(target_str)
                if target_pure.is_absolute():
                    entry_findings.append(Finding("SYMLINK_ABSOLUTE", rel, "absolute symlink target exposes local layout"))
                if ".." in target_pure.parts or any(p == ".." for p in PurePosixPath(rel).parts):
                    entry_findings.append(Finding("SYMLINK_ESCAPE", rel, "symlink target contains relative escape ('..')"))
                resolved = (path.parent / target_pure).resolve()
                if not resolved.is_relative_to(repo_root.resolve()):
                    # The resolved target is an absolute host path, and on
                    # Windows a junction into a private directory resolves to
                    # exactly the kind of path this audit exists to keep out of
                    # published output. Both non-JSON CLIs print a finding's
                    # detail verbatim into audit and CI logs, so state the
                    # containment failure without echoing where it pointed.
                    entry_findings.append(Finding("SYMLINK_ESCAPE", rel, "symlink target escapes repository root"))
            except (OSError, ValueError):
                entry_findings.append(Finding("SYMLINK_UNREADABLE", rel, "unreadable symlink target"))

        # Check gitlink
        if entry.kind == "gitlink" or entry.mode == "160000":
            if not manifest_comp or manifest_comp.get("disposition") != "approved_submodule":
                entry_findings.append(Finding("GITLINK", rel, f"submodule/gitlink reference at {entry.sha} requires explicit manifest approval"))

        # Check size ceiling
        if size > 25 * 1024 * 1024:
            entry_findings.append(Finding("SIZE", rel, f"unexpectedly large candidate file: {size} bytes"))

        # Magic detection
        magic = _magic_kind(raw_bytes, rel) or "none"
        if magic != "none":
            # Magic detection is an independent defence-in-depth layer and must
            # stay active for explicitly included files. The previous rule
            # exempted any PGF or SPIR-V blob merely for living under font/ or
            # src/ -- a location-based pass that would have waved through a font
            # binary added under a new name in an included directory.
            #
            # A path the canonical policy already excludes has produced the
            # stronger POLICY_EXCLUDED_PRESENT finding above, so it is not
            # re-reported here; everything else with binary magic must be either
            # explicitly dispositioned in the release manifest or reported.
            policy_excluded = resolution is not None and resolution.is_excluded
            if policy_excluded:
                pass
            elif waiver_holds:
                pass
            else:
                waiver_refused_a_finding = waiver_refused_a_finding or waiver_claimed
                entry_findings.append(Finding("MAGIC", rel, magic))

        text_str = _decode_text_safe(raw_bytes)
        is_binary = _is_binary_bytes(raw_bytes) if raw_bytes is not None else False
        text_binary_kind = "binary" if is_binary else "text"

        if is_binary and magic == "none" and entry.kind not in ("symlink", "gitlink"):
            if rel.startswith(VFPU_TABLE_PREFIX):
                # With a trusted base, a table the base carries is exempt only as the bytes the
                # base carries, and a table the base's profile declares without carrying it is not
                # exempt; a table new to the base is the admission's decision.
                if trusted_waiver_base is not None and trusted_waiver_base.unavailable:
                    entry_findings.append(Finding(
                        "MAGIC_UNKNOWN", rel,
                        f"unknown binary magic: the {VFPU_TABLE_PREFIX} exemption needs a merge base "
                        f"to hold the file to ({trusted_waiver_base.unavailable})"))
                elif (
                    trusted_waiver_base is not None
                    and (rel in trusted_waiver_base.paths or rel in trusted_waiver_base.declared)
                    and sha256 != trusted_waiver_base.blob_sha256.get(rel)
                ):
                    entry_findings.append(Finding(
                        "MAGIC_UNKNOWN", rel,
                        f"unknown binary magic: the {VFPU_TABLE_PREFIX} exemption covers only the "
                        "file the trusted base carries at this path"))
            elif waiver_holds:
                pass
            elif waiver_claimed:
                # The manifest component dispositions these bytes only as the binary it pins.
                waiver_refused_a_finding = True
                entry_findings.append(Finding("MAGIC_UNKNOWN", rel, "unknown binary magic is not the binary the release manifest approves"))
            elif (
                disp in ("unclassified", "excluded_pending_qualified_review")
                or exhaustive
                or trusted_waiver_base is not None
            ):
                # A manifest component of any other disposition approves no bytes: it is part of
                # the tree under audit, and it pins nothing the audit could hold the file to.
                entry_findings.append(Finding(
                    "MAGIC_UNKNOWN", rel,
                    "unknown binary magic requires a release-manifest binary waiver that pins these bytes"))

        # With a trusted base every refusal is reported, whether or not the bytes raised a binary
        # finding in this audit: the base must never come to hold a waiver or a pin that this
        # check refuses. Without one, a refusal is reported with the finding it restores.
        if waiver_refusal is not None and (waiver_refused_a_finding or trusted_waiver_base is not None):
            entry_findings.append(Finding(waiver_refusal[0], rel, waiver_refusal[1]))

        if (exhaustive or public_scope) and not manifest_comp and prov == "unclassified":
            entry_findings.append(Finding("UNCLASSIFIED_PATH", rel, "tracked path has no explicit manifest provenance classification"))

        # LFS Pointer & .gitattributes check
        matches_lfs_attr = any(fnmatch.fnmatch(rel, pat) for pat in lfs_patterns)
        if entry.kind == "lfs_pointer" or (text_str and is_git_lfs_pointer(text_str)):
            if not matches_lfs_attr and lfs_patterns:
                entry_findings.append(Finding("LFS_UNTRACKED_POINTER", rel, "Git LFS pointer file is not tracked in .gitattributes"))
        elif matches_lfs_attr and entry.kind == "file":
            entry_findings.append(Finding("LFS_MISMATCH", rel, "file matches .gitattributes LFS pattern but is not a valid LFS pointer"))

        if text_str and not is_binary:
            if _spdx_required(rel) and "SPDX-License-Identifier:" not in "\n".join(text_str.splitlines()[:8]):
                entry_findings.append(Finding("SPDX", rel, "missing SPDX identifier in first eight lines"))

        # The leak scans read every file: bytes the text checks class as binary or cannot decode
        # are scanned through a lossy decode, so a capture is not cleared by its encoding.
        leak_text = text_str if (text_str and not is_binary) else None
        leak_text_is_text = leak_text is not None
        if leak_text is None and raw_bytes and entry.kind not in ("symlink", "gitlink"):
            leak_text, leak_text_is_text = _leak_scan_text(raw_bytes)
        if leak_text:
            # Every text file: a key literal outside the reviewed table fails whatever the
            # suffix (C syntax for C-like sources, the parser fallback for the rest).
            if leak_text_is_text:
                for line in private_key_literal_lines(rel, leak_text):
                    entry_findings.append(Finding("PRIVATE_KEY", rel, f"direct 16-byte key literal at line {line}"))

            if is_keystore_content(rel, leak_text):
                entry_findings.append(Finding(
                    "KEYFILE_CONTENT", rel,
                    "local-only KeyStore content (issue #295); key files must never be tracked or packaged",
                ))

            # Opaque bytes skip only the UNC shape: two backslashes and two short names is a
            # chance match in a font or a lookup table, while the other shapes need a literal
            # profile, mount or temp-directory name.
            if (
                WINDOWS_USER_PATH.search(leak_text)
                or POSIX_USER_PATH.search(leak_text)
                or WSL_USER_PATH.search(leak_text)
                or (leak_text_is_text and UNC_PATH.search(leak_text))
                or ONEDRIVE_PATH.search(leak_text)
                or TEMP_PATH.search(leak_text)
            ):
                entry_findings.append(Finding("LOCAL_PATH", rel, "contains an absolute user-profile or local path"))
            elif policy and policy.private_roots and rel != "assets/public_source_profile.json":
                text_lower = leak_text.lower()
                for root_str in policy.private_roots:
                    # Also the escaped spelling a JSON, C or Python literal stores.
                    spellings = (root_str.lower(), root_str.lower().replace("\\", "\\\\"))
                    if any(spelling in text_lower for spelling in spellings):
                        entry_findings.append(
                            Finding("LOCAL_PATH", rel, f"contains configured private root {root_str!r}")
                        )
                        break

            if rel != "assets/public_source_profile.json" and all_private_root_patterns:
                for pat in all_private_root_patterns:
                    if pat.search(leak_text):
                        entry_findings.append(
                            Finding("LOCAL_PATH", rel, "contains configured out-of-band private root")
                        )
                        break

        findings.extend(entry_findings)
        for f in entry_findings:
            finding_map.setdefault(rel, []).append(f)

        status_str = "FAIL" if entry_findings else "OK"
        file_finding_strs = [f"{f.code}: {f.detail}" for f in entry_findings]

        semantics_list.append(
            FileSemantics(
                path=rel,
                mode=entry.mode,
                working_mode=entry.working_mode or entry.mode,
                index_sha=entry.sha,
                size=size,
                sha256=sha256,
                kind=entry.kind,
                text_binary=text_binary_kind,
                magic=magic,
                provenance_class=prov,
                license_expression=lic,
                notice_owner=notice,
                generated_source=gen,
                release_disposition=disp,
                public_scope_included=pub_scope,
                status=status_str,
                findings=file_finding_strs,
            )
        )

    audited_paths = {e.path for e in entries}
    findings.extend(_notice_link_findings(repo_root, index_view))
    findings.extend(_action_pin_findings(repo_root, audited_paths, index_view))
    if public_scope or exhaustive:
        findings.extend(_debt_budget_findings(repo_root, paths, index_view))

    sorted_findings = sorted(findings, key=lambda item: (item.path.lower(), item.code, item.detail))
    sorted_semantics = sorted(semantics_list, key=lambda s: s.path.lower())

    return sorted_findings, sorted_semantics


def audit_entries(
    entries: list[GitEntry],
    manifest_path: Path | None = None,
    public_scope: bool = False,
    secret_scan_report: Path | None = None,
    repo_root: Path = ROOT,
    exhaustive: bool = False,
    is_candidate_root: bool = False,
    content_source: str = CONTENT_INDEX,
    policy_path: Path | None = None,
    export_path: Path | None = None,
    expected_tree_sha: str | None = None,
    provenance_ledger_path: Path | None = None,
    trusted_manifest_path: Path | None = None,
    committed_tree_ref: str | None = None,
    tree_repo_root: Path | None = None,
    extra_private_roots: list[str] | None = None,
    trusted_waiver_base: TrustedWaiverBase | None = None,
) -> list[Finding]:
    findings, _ = audit_entries_with_semantics(
        entries=entries,
        manifest_path=manifest_path,
        public_scope=public_scope,
        secret_scan_report=secret_scan_report,
        repo_root=repo_root,
        exhaustive=exhaustive,
        is_candidate_root=is_candidate_root,
        content_source=content_source,
        policy_path=policy_path,
        export_path=export_path,
        expected_tree_sha=expected_tree_sha,
        provenance_ledger_path=provenance_ledger_path,
        trusted_manifest_path=trusted_manifest_path,
        committed_tree_ref=committed_tree_ref,
        tree_repo_root=tree_repo_root,
        extra_private_roots=extra_private_roots,
        trusted_waiver_base=trusted_waiver_base,
    )
    return findings


def generate_manifest_report(
    entries: list[GitEntry],
    findings: list[Finding],
    semantics: list[FileSemantics] | None = None,
    repo_root: Path = ROOT,
    profile: str = "public-safe-v1",
    secret_scan_report: Path | None = None,
    is_candidate_root: bool = False,
    content_source: str = CONTENT_INDEX,
    git_commit: str | None = None,
) -> dict:

    content_source = _resolve_content_source(content_source, is_candidate_root)

    if semantics is None:
        _, semantics = audit_entries_with_semantics(
            entries,
            repo_root=repo_root,
            secret_scan_report=secret_scan_report,
            is_candidate_root=is_candidate_root,
            content_source=content_source,
        )

    if git_commit is None:
        try:
            git_commit = _git_output(["rev-parse", "HEAD"], repo_root=repo_root).strip()
        except Exception:
            git_commit = "unknown"

    canonical_entries = [asdict(s) for s in semantics]
    entry_json_canonical = json.dumps(canonical_entries, sort_keys=True)
    aggregate_hash = hashlib.sha256(entry_json_canonical.encode("utf-8")).hexdigest()

    secret_scan_status = "ingested" if secret_scan_report else "not_run"

    text_count = sum(1 for s in semantics if s.text_binary == "text")
    binary_count = sum(1 for s in semantics if s.text_binary == "binary")
    symlink_count = sum(1 for s in semantics if s.kind == "symlink")
    gitlink_count = sum(1 for s in semantics if s.kind == "gitlink")
    lfs_count = sum(1 for s in semantics if s.kind == "lfs_pointer")

    return {
        "status": "FAIL" if findings else "OK",
        "total_files": len(semantics),
        "total_findings": len(findings),
        "meta": {
            "tool_version": TOOL_VERSION,
            "schema_version": SCHEMA_VERSION,
            "git_commit": git_commit,
            "content_source": content_source,
            "profile": profile,
            "secret_scan_status": secret_scan_status,
            "aggregate_manifest_sha256": aggregate_hash,
        },
        "summary": {
            "total_files": len(semantics),
            "total_findings": len(findings),
            "text_files": text_count,
            "binary_files": binary_count,
            "symlinks": symlink_count,
            "gitlinks": gitlink_count,
            "lfs_pointers": lfs_count,
        },
        "findings": [asdict(f) for f in findings],
        "files": canonical_entries,
    }


@overload
def export_csv_manifest_report(
    entries_or_semantics: list[GitEntry],
    findings_or_output: list[Finding],
    output_path_or_none: Path,
    repo_root: Path = ...,
    is_candidate_root: bool = ...,
    content_source: str = ...,
) -> None: ...


@overload
def export_csv_manifest_report(
    entries_or_semantics: list[FileSemantics],
    findings_or_output: Path,
    output_path_or_none: None = None,
    repo_root: Path = ...,
    is_candidate_root: bool = ...,
    content_source: str = ...,
) -> None: ...


def export_csv_manifest_report(
    entries_or_semantics: list[GitEntry] | list[FileSemantics],
    findings_or_output: list[Finding] | Path,
    output_path_or_none: Path | None = None,
    repo_root: Path = ROOT,
    is_candidate_root: bool = False,
    content_source: str = CONTENT_INDEX,
) -> None:
    semantics: list[FileSemantics] = []
    output_path: Path

    if isinstance(output_path_or_none, Path):
        # Called with (entries, findings, output_path)
        entries: list[GitEntry] = []
        for item in entries_or_semantics:
            if not isinstance(item, GitEntry):
                raise TypeError(f"expected GitEntry in entries list, got {type(item).__name__}")
            entries.append(item)
        output_path = output_path_or_none
        _, semantics = audit_entries_with_semantics(
            entries,
            repo_root=repo_root,
            is_candidate_root=is_candidate_root,
            content_source=content_source,
        )
    else:
        # Called with (semantics, output_path)
        if not isinstance(findings_or_output, Path):
            raise TypeError(f"expected output Path, got {type(findings_or_output).__name__}")
        for item in entries_or_semantics:
            if not isinstance(item, FileSemantics):
                raise TypeError(f"expected FileSemantics in semantics list, got {type(item).__name__}")
            semantics.append(item)
        output_path = findings_or_output

    fieldnames = [
        "path",
        "mode",
        "working_mode",
        "index_sha",
        "size",
        "sha256",
        "kind",
        "text_binary",
        "magic",
        "provenance_class",
        "license_expression",
        "notice_owner",
        "generated_source",
        "release_disposition",
        "public_scope_included",
        "status",
        "findings",
    ]
    with output_path.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fieldnames)
        writer.writeheader()
        for s in semantics:
            row = asdict(s)
            row["findings"] = "; ".join(row["findings"])
            writer.writerow(row)


def _committed_tree_entries(tree_sha: str, source_repo: Path) -> list[tuple[str, str, str]]:
    """``(path, mode, blob id)`` for every entry of a tree, refusing what cannot be audited as a file.

    Read with ``git ls-tree``, so the list is the tree's own and no attribute of the tree can shorten it.
    Refused: an entry that is not a regular file (a symlink or a submodule has no file bytes to audit), a
    path that would leave the destination or name Git's own directory, and two paths that differ only in
    letter case, which a case-insensitive file system would write as one file and so hide the other.
    """
    listing = subprocess.run(
        ["git", "ls-tree", "-r", "-z", "--full-tree", tree_sha], cwd=source_repo,
        env=isolated_git_env(root=source_repo), capture_output=True, check=True,
    ).stdout
    entries: list[tuple[str, str, str]] = []
    folded: dict[str, str] = {}
    for record in listing.split(b"\0"):
        if not record:
            continue
        meta, separator, raw_path = record.partition(b"\t")
        fields = meta.decode("ascii", errors="replace").split()
        if not separator or len(fields) != 3:
            raise RuntimeError(f"unreadable git ls-tree record: {record[:80]!r}")
        mode, kind, object_id = fields
        try:
            path = raw_path.decode("utf-8")
        except UnicodeDecodeError as error:
            raise RuntimeError(f"committed tree path is not UTF-8: {raw_path[:80]!r}") from error
        if kind != "blob" or mode not in ("100644", "100755"):
            raise RuntimeError(f"committed tree entry is not a regular file: {path} (mode {mode}, {kind})")
        parts = path.split("/")
        if (path.startswith("/") or "\\" in path or ":" in path
                or any(part in ("", ".", "..") or part.lower() == ".git" for part in parts)):
            raise RuntimeError(f"unsafe path in committed tree: {path}")
        key = path.casefold()
        if key in folded:
            raise RuntimeError(f"committed tree paths differ only in letter case: {folded[key]} and {path}")
        folded[key] = path
        entries.append((path, mode, object_id))
    return entries


def _commit_of(ref: str, source_repo: Path) -> str:
    """The commit ``ref`` names, for the report; ``unknown`` for a bare tree id (also accepted)."""
    try:
        return _git_output(["rev-parse", "--verify", "--quiet", "--end-of-options", f"{ref}^{{commit}}"],
                           source_repo).strip()
    except RuntimeError:
        return "unknown"


def _materialize_committed_tree(
    ref: str, source_repo: Path, entries_out: list[tuple[str, str, str]] | None = None,
) -> tuple[Path, str]:
    """Materialize a commit/tree into a disposable directory for exact-byte audit.

    Every file is written from the tree's own objects (``git ls-tree``, ``git cat-file``). ``git archive``
    is not used: it leaves out a path marked ``export-ignore`` and rewrites one marked ``export-subst``,
    and both attributes come from the ``.gitattributes`` of the tree under audit, so one line there would
    hide a file from the audit. ``entries_out``, when given, receives the tree's ``git ls-tree`` list.
    """
    tree_sha = _git_output(["rev-parse", "--verify", "--end-of-options", f"{ref}^{{tree}}"], source_repo).strip()
    entries = _committed_tree_entries(tree_sha, source_repo)
    if entries_out is not None:
        entries_out[:] = entries
    batch = subprocess.run(
        ["git", "cat-file", "--batch"], cwd=source_repo, env=isolated_git_env(root=source_repo),
        input="".join(f"{object_id}\n" for _path, _mode, object_id in entries).encode("ascii"),
        capture_output=True, check=True,
    ).stdout
    destination = Path(tempfile.mkdtemp(prefix="nakagawa-committed-audit-"))
    try:
        position = 0
        for path, mode, object_id in entries:
            newline = batch.find(b"\n", position)
            header = batch[position:newline].decode("ascii", errors="replace").split() if newline != -1 else []
            if len(header) != 3 or header[0] != object_id or header[1] != "blob" or not header[2].isdigit():
                raise RuntimeError(f"git cat-file did not return blob {object_id} for {path}")
            size = int(header[2])
            data = batch[newline + 1:newline + 1 + size]
            if len(data) != size or batch[newline + 1 + size:newline + 2 + size] != b"\n":
                raise RuntimeError(f"truncated git cat-file payload for {path}")
            position = newline + 1 + size + 1
            target = destination.joinpath(*path.split("/"))
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
            if mode == "100755":
                target.chmod(target.stat().st_mode | 0o111)
        if position != len(batch):
            raise RuntimeError("git cat-file returned more output than the tree's blobs")
    except BaseException:
        shutil.rmtree(destination, ignore_errors=True)
        raise
    return destination, tree_sha


def _load_trusted_waiver_base(ref: str, source_repo: Path) -> TrustedWaiverBase:
    """Read a trusted base commit's binary waivers from its own objects.

    The base's path list is ``git ls-tree``'s; its release manifest, its publication profile,
    the files that manifest waives and its VFPU tables are read with ``git cat-file``. Nothing
    comes from the tree under audit. A base whose manifest or profile cannot be read is an error:
    the audit must not run as if no waiver were pinned or no path were declared.
    """
    tree_sha = _git_output(["rev-parse", "--verify", "--end-of-options", f"{ref}^{{tree}}"], source_repo).strip()
    blob_ids = {path: (mode, object_id) for path, mode, object_id in _committed_tree_entries(tree_sha, source_repo)}

    def read(paths: list[str]) -> dict[str, bytes]:
        blobs = read_indexed_blobs_batch(
            [GitEntry(blob_ids[path][0], blob_ids[path][1], "0", path, "file", working_mode=blob_ids[path][0])
             for path in paths],
            source_repo,
        )
        data: dict[str, bytes] = {}
        for path in paths:
            raw, error = blobs.get(path, (None, "not returned by git cat-file"))
            if raw is None or error:
                raise RuntimeError(f"trusted base file {path} is unreadable: {error}")
            data[path] = raw
        return data

    manifest_rel = "assets/release_manifest.json"
    if manifest_rel not in blob_ids:
        raise RuntimeError(f"the trusted base has no {manifest_rel}")
    manifest_map, manifest_findings = load_release_manifest_bytes(read([manifest_rel])[manifest_rel], manifest_rel)
    if manifest_findings:
        raise RuntimeError(
            f"the trusted base's {manifest_rel} is unusable: "
            f"{manifest_findings[0].code}: {manifest_findings[0].detail}")
    waivers = {
        path: (component["disposition"], _manifest_pin(component))
        for path, component in manifest_map.items()
        if component.get("disposition") in BINARY_WAIVER_DISPOSITIONS
    }
    profile_rel = "assets/public_source_profile.json"
    if profile_rel not in blob_ids:
        raise RuntimeError(f"the trusted base has no {profile_rel}")
    try:
        profile = json.loads(read([profile_rel])[profile_rel].decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise RuntimeError(f"the trusted base's {profile_rel} is unusable: {error}") from error
    declared = profile.get("include_paths") if isinstance(profile, dict) else None
    if not isinstance(declared, list) or not all(isinstance(path, str) for path in declared):
        raise RuntimeError(f"the trusted base's {profile_rel} is unusable: include_paths must be a list of strings")
    carried = sorted(path for path in blob_ids if path in waivers or path.startswith(VFPU_TABLE_PREFIX))
    return TrustedWaiverBase(
        paths=frozenset(blob_ids),
        waivers=waivers,
        blob_sha256={path: hashlib.sha256(data).hexdigest() for path, data in read(carried).items()},
        blob_ids={path: blob_ids[path][1] for path in carried},
        declared=frozenset(declared),
    )


def main(argv: list[str] | None = None) -> int:
    # A materialized committed tree is disposable: remove it however the audit ends.
    disposable: list[Path] = []
    try:
        return _main(argv, disposable)
    finally:
        for path in disposable:
            shutil.rmtree(path, ignore_errors=True)


def _main(argv: list[str] | None, disposable: list[Path]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--tracked-only",
        action="store_true",
        help="audit only Git-tracked files (FAST pre-commit tripwire mode); default includes untracked candidates",
    )
    parser.add_argument(
        "--worktree",
        action="store_true",
        help=(
            "audit the bytes currently on disk instead of the staged Git blobs; use this "
            "for an interactive check of the tree you are looking at, and the default "
            "index mode for pre-commit/pre-push and release-export gates"
        ),
    )
    parser.add_argument(
        "--manifest",
        type=Path,
        default=None,
        help="Path to release manifest for disposition lookups",
    )
    parser.add_argument(
        "--candidate-root",
        type=Path,
        help="Audit a materialized candidate directory instead of the current Git worktree",
    )
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=None,
        help="Repository whose index/worktree is audited (defaults to the repository containing this tool)",
    )
    parser.add_argument(
        "--committed-tree",
        type=str,
        help="Audit an exact commit/tree ref by materializing its blobs; policy and ledger remain externally trusted",
    )
    parser.add_argument(
        "--candidate-tree",
        action="store_true",
        help="Run exhaustive candidate-public-tree manifest gate audit",
    )
    parser.add_argument(
        "--profile",
        type=str,
        default="public-safe-v1",
        help=(
            "Report label for the policy profile. This does NOT select policy: the "
            "canonical policy is always read from --policy (see below), and the label "
            "only names it in the reports."
        ),
    )
    parser.add_argument(
        "--policy",
        type=Path,
        default=None,
        help=(
            "Path to the canonical publication-eligibility policy "
            "(default: <audit root>/assets/public_source_profile.json). This file is "
            "authoritative for which paths may be published; unknown paths are rejected."
        ),
    )
    parser.add_argument(
        "--trusted-manifest",
        type=Path,
        default=None,
        help="Externally trusted release manifest used to prevent candidate control substitution",
    )
    parser.add_argument(
        "--trusted-base",
        type=str,
        default=None,
        help=(
            "Trusted base commit, read from --repo-root's objects (in the attestation, the merge "
            "base with the default branch). A path that commit already carries, or that its "
            "manifest already waives, keeps a binary waiver (the release manifest's "
            "approved_binary and optional_excluded_if_unverified, and the assets/vfpu/ "
            "exemption) only for bytes the base vouches for: the file it carries, or, where it "
            "carries none, the SHA-256 its own manifest pins. Without it the audited manifest's "
            "own pin is used, which the tree under audit can rewrite."
        ),
    )
    parser.add_argument(
        "--private-root",
        action="append",
        default=[],
        help=(
            "Out-of-band private root path to forbid across tracked files (O-01). "
            "May also be specified via PUBLISH_AUDIT_PRIVATE_ROOTS."
        ),
    )
    parser.add_argument(
        "--provenance-ledger",
        type=Path,
        default=None,
        help=(
            "Externally trusted explicit provenance ledger. Without one, attestation claims in the "
            "candidate's own ledger cannot be verified and the audit reports PROVENANCE_UNVERIFIED "
            "(blocked). The release flow must supply this; the developer tripwire uses "
            "--provenance-self-consistency instead."
        ),
    )
    parser.add_argument(
        "--provenance-self-consistency",
        action="store_true",
        help=(
            "Provenance scope for developer tripwires: check the audited ledger for candidate-internal "
            "consistency (coverage, resolution, content hashes) without asserting attestation authenticity; "
            "attestation requires --provenance-ledger in the release flow."
        ),
    )
    parser.add_argument(
        "--export",
        type=Path,
        default=None,
        help="Path to the generated publication export that must describe the current policy "
             "(default: <audit root>/PUBLIC_EXPORT.json)",
    )
    parser.add_argument(
        "--expect-tree",
        type=str,
        default=None,
        help=(
            "Git tree SHA proposed for publication. The audit fails unless the tree it "
            "actually read is this exact tree, which binds the audit result to the bytes "
            "being pushed."
        ),
    )
    parser.add_argument(
        "--manifest-out",
        type=Path,
        help="Path to write full JSON audit manifest output",
    )
    parser.add_argument(
        "--csv-out",
        type=Path,
        help="Path to write full CSV audit manifest report",
    )
    parser.add_argument(
        "--secret-scan-report",
        type=Path,
        help="Path to external Betterleaks/Gitleaks-compatible JSON findings report to ingest and check",
    )
    parser.add_argument(
        "--gitleaks-report",
        dest="secret_scan_report",
        type=Path,
        help=argparse.SUPPRESS,
    )
    parser.add_argument(
        "--public-scope",
        action="store_true",
        help="Audit candidate public tree scope (fails if unresolved assets marked non-public are present)",
    )
    parser.add_argument(
        "--admission-pending-base",
        metavar="REF",
        default=None,
        help=(
            "Local hooks only: for a path absent from the admission base whose only findings say the "
            "maintainer has not admitted it yet (" + ", ".join(sorted(ADMISSION_PENDING_CODES)) + "), report "
            "them as an ADMISSION_PENDING warning instead of failing. A high-risk name, and every other "
            "finding, stays fatal. Ignored on a hosted runner (GITHUB_ACTIONS=true). Refused with "
            "--committed-tree and --candidate-root, the trusted and release audits. With "
            f"{TRUSTED_LEDGER_ENV} naming the maintainer's detailed ledger, a new binary also passes when an "
            "admission beside that ledger binds exactly its path and bytes"
        ),
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Print JSON report to stdout instead of text summary",
    )
    parser.add_argument("--artifact", type=Path, metavar="ARCHIVE_OR_DIRECTORY",
                        help="audit a closed portable release artifact (a ZIP, a Linux <name>.tar.gz "
                             "holding one <name>/ folder, or a directory) instead of a source tree")
    parser.add_argument("--artifact-reference", type=Path,
                        help="independently approved release pin JSON or verified reference layout")
    parser.add_argument("--approved-bundle", type=Path,
                        help="separately verified candidate bundle for a layout reference")
    parser.add_argument("--attested-bundle", type=Path,
                        help="separately verified pre-sign bundle for a signed layout reference")
    parser.add_argument("--approved-prereqs", type=Path,
                        help="separately reconstructed pinned prerequisites for a layout reference")
    args = parser.parse_args(argv)

    artifact_options = {"artifact", "artifact_reference", "approved_bundle", "approved_prereqs", "attested_bundle", "json"}
    if args.artifact is not None:
        if args.artifact_reference is None:
            parser.error("--artifact requires --artifact-reference")
        if any(val != parser.get_default(name) for name, val in vars(args).items() if name not in artifact_options):
            parser.error("--artifact cannot be combined with source-tree audit options")
        try:
            for approved in (args.artifact_reference, args.approved_bundle, args.approved_prereqs, args.attested_bundle):
                if approved is not None:
                    require_separate_artifact_paths(args.artifact, approved)
            reference = load_artifact_reference(args.artifact_reference, approved_bundle=args.approved_bundle,
                                                approved_prereqs=args.approved_prereqs, attested_bundle=args.attested_bundle)
            audit_artifact(args.artifact, reference)
        except ArtifactAuditError as exc:
            print(f"artifact audit: FAIL: {exc}", file=sys.stderr)
            return 1
        if args.json:
            print(json.dumps({"event": "artifact-audit", "source_commit": reference.source_commit,
                              "files": len(reference.files), "empty_folders": len(reference.empty_folders)}))
        else:
            print(f"artifact audit: OK ({len(reference.files)} files, source {reference.source_commit})")
        return 0
    if any(getattr(args, name) is not None for name in
           ("artifact_reference", "approved_bundle", "approved_prereqs", "attested_bundle")):
        parser.error("release reference options require --artifact")

    if args.committed_tree and (args.candidate_root or args.worktree):
        print(
            "publication audit failed: --committed-tree cannot be combined with --candidate-root or --worktree",
            file=sys.stderr,
        )
        return 2
    if args.admission_pending_base is not None and (args.committed_tree or args.candidate_root):
        # The trusted attestation audits --committed-tree and a release audits --candidate-root: an unadmitted
        # path stays a failure there whatever a caller passes.
        print(
            "publication audit failed: --admission-pending-base is for the local hooks only and cannot be "
            "combined with --committed-tree or --candidate-root",
            file=sys.stderr,
        )
        return 2

    audit_repo_root = args.repo_root.absolute() if args.repo_root else ROOT
    committed_audit_root: Path | None = None
    committed_tree_sha: str | None = None
    committed_tree_list: list[tuple[str, str, str]] = []
    committed_commit: str | None = None
    if args.committed_tree:
        try:
            # Resolve the name once, so the report's commit and the audited tree are the same object.
            committed_commit = _commit_of(args.committed_tree, audit_repo_root)
            ref = args.committed_tree if committed_commit == "unknown" else committed_commit
            committed_audit_root, committed_tree_sha = _materialize_committed_tree(
                ref, audit_repo_root, entries_out=committed_tree_list,
            )
            disposable.append(committed_audit_root)
        except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
            print(f"publication audit failed: cannot materialize committed tree: {error}", file=sys.stderr)
            return 2
        audit_root = committed_audit_root
    else:
        audit_root = args.candidate_root.absolute() if args.candidate_root else audit_repo_root
    trusted_waiver_base: TrustedWaiverBase | None = None
    if args.trusted_base is not None:
        if not args.trusted_base.strip():
            # An empty value must not run the audit as if no base had been named.
            print("publication audit failed: --trusted-base names no commit", file=sys.stderr)
            return 2
        try:
            trusted_waiver_base = _load_trusted_waiver_base(args.trusted_base, audit_repo_root)
        except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
            print(f"publication audit failed: cannot read the trusted base: {error}", file=sys.stderr)
            return 2
    elif args.admission_pending_base is not None:
        from policy_sync import hosted_runner  # noqa: PLC0415  (only this option needs it)

        if not hosted_runner():
            # The local hooks hold the tree to the merge base, as the trusted attestation does, so
            # replaced bytes at an approved path are refused before the push publishes them, and a
            # binary new to the base passes only as a clean screenshot (#5111).
            try:
                base_commit = admission_base_commit(args.admission_pending_base, audit_root)
                trusted_waiver_base = replace(
                    _load_trusted_waiver_base(base_commit, audit_repo_root), before_admission=True)
            except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
                # Fail closed: with no base, nothing is new (below), so no unadmitted finding is
                # relieved, and the tree's own pins cannot tell an approved binary from a re-pinned
                # replacement, so no binary waiver holds and every waived binary is refused.
                print(f"publication audit: no merge base to hold waivers to ({error}); every binary "
                      "waiver is refused", file=sys.stderr)
                trusted_waiver_base = TrustedWaiverBase(
                    paths=frozenset(), waivers={}, blob_sha256={}, declared=frozenset(),
                    before_admission=True, unavailable=" ".join(str(error).split()) or "no base")
            ledger_name = os.environ.get(TRUSTED_LEDGER_ENV, "").strip()
            if ledger_name:
                try:
                    trusted_waiver_base = replace(
                        trusted_waiver_base, admitted=load_admitted_binaries(Path(ledger_name), audit_repo_root))
                except RuntimeError as error:
                    print(f"publication audit failed: cannot use the trusted ledger that {TRUSTED_LEDGER_ENV} "
                          f"names: {error}", file=sys.stderr)
                    return 2
    manifest_path = args.manifest or (audit_root / "assets" / "release_manifest.json")
    is_exhaustive = args.candidate_tree or bool(args.manifest_out) or bool(args.csv_out) or args.public_scope
    is_cand_root = bool(args.candidate_root)

    if args.worktree and args.candidate_root:
        print(
            "publication audit failed: --worktree audits the Git working tree and cannot be "
            "combined with --candidate-root, which audits a materialized directory",
            file=sys.stderr,
        )
        return 2

    content_source = (
        CONTENT_COMMITTED if args.committed_tree else
        (CONTENT_CANDIDATE if is_cand_root else (CONTENT_WORKTREE if args.worktree else CONTENT_INDEX))
    )

    try:
        if args.committed_tree:
            entries = _committed_entries(audit_root, committed_tree_list)
        elif args.candidate_root:
            entries = _get_filesystem_entries(audit_root)
        else:
            entries = _get_git_entries(args.tracked_only, repo_root=audit_root, content_source=content_source)
    except (RuntimeError, UnicodeDecodeError) as error:
        print(f"publication audit failed: {error}", file=sys.stderr)
        return 2

    ledger_accepted: list[Finding] = []
    findings, semantics = audit_entries_with_semantics(
        entries,
        manifest_path=manifest_path,
        public_scope=args.public_scope,
        secret_scan_report=args.secret_scan_report,
        repo_root=audit_root,
        exhaustive=is_exhaustive,
        is_candidate_root=is_cand_root,
        content_source=content_source,
        # The policy comes from the *auditing* repository, never from the tree under
        # audit. A materialized candidate carries its own copy of
        # assets/public_source_profile.json; honouring that copy would let the
        # artifact being gated supply the rules it is gated by -- an old or edited
        # profile inside the candidate would silently weaken or disable the gate.
        # --policy remains available to point at a specific trusted policy on purpose.
        policy_path=args.policy or (audit_repo_root / "assets" / "public_source_profile.json"),
        export_path=args.export or (audit_root / "PUBLIC_EXPORT.json"),
        expected_tree_sha=args.expect_tree or committed_tree_sha,
        provenance_ledger_path=args.provenance_ledger,
        provenance_self_consistency=args.provenance_self_consistency,
        trusted_manifest_path=args.trusted_manifest,
        committed_tree_ref=args.committed_tree,
        tree_repo_root=audit_repo_root,
        extra_private_roots=args.private_root,
        trusted_waiver_base=trusted_waiver_base,
        ledger_accepted=ledger_accepted,
    )
    for finding in ledger_accepted:
        print(f"{finding.code}: {finding.path}: {finding.detail}", file=sys.stderr)
    pending: list[Finding] = []
    if args.admission_pending_base is not None:
        from policy_sync import hosted_runner  # noqa: PLC0415  (only this option needs it)

        if hosted_runner():
            # The hosted hygiene job runs the same hook entry as a local commit: fail closed there.
            print("publication audit: --admission-pending-base is ignored on a hosted runner "
                  "(GITHUB_ACTIONS=true); every finding stays fatal", file=sys.stderr)
        else:
            try:
                base_paths = admission_base_paths(args.admission_pending_base, audit_root)
            except (OSError, RuntimeError) as error:
                # Fail closed: without a base nothing can be shown to be new, so every finding stays fatal.
                print(f"publication audit: no admission-pending base ({error}); every finding stays fatal",
                      file=sys.stderr)
            else:
                findings, pending = split_admission_pending(findings, base_paths)
    for path in sorted({finding.path for finding in pending}):
        codes = ", ".join(sorted({finding.code for finding in pending if finding.path == path}))
        print(f"ADMISSION_PENDING (warning): {path}: {codes}: {ADMISSION_PENDING_NOTE}", file=sys.stderr)
    report = generate_manifest_report(
        entries,
        findings,
        semantics,
        repo_root=audit_root,
        profile=args.profile,
        secret_scan_report=args.secret_scan_report,
        is_candidate_root=is_cand_root,
        content_source=content_source,
        git_commit=committed_commit,
    )

    if args.manifest_out:
        args.manifest_out.parent.mkdir(parents=True, exist_ok=True)
        args.manifest_out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")
        print(f"Wrote audit manifest to {args.manifest_out}")

    if args.csv_out:
        args.csv_out.parent.mkdir(parents=True, exist_ok=True)
        export_csv_manifest_report(
            semantics,
            args.csv_out,
            is_candidate_root=is_cand_root,
            content_source=content_source,
        )
        print(f"Wrote CSV audit manifest report to {args.csv_out}")

    if args.json:
        # Secret-scan findings are redacted at ingestion, but keep the machine
        # readable stdout contract conservative too: manifest files retain the
        # detailed audit record, while CLI output never logs finding details.
        safe_report = {
            "status": "FAIL" if findings else "OK",
            "total_files": len(semantics),
            "total_findings": len(findings),
            "meta": {
                "tool_version": TOOL_VERSION,
                "schema_version": SCHEMA_VERSION,
                "git_commit": report["meta"]["git_commit"],
                "content_source": content_source,
                "profile": args.profile,
                "secret_scan_status": "ingested" if args.secret_scan_report else "not_run",
                "aggregate_manifest_sha256": report["meta"]["aggregate_manifest_sha256"],
            },
            "summary": report["summary"],
            "findings": [{"code": finding.code, "path": finding.path} for finding in findings],
            "admission_pending": [{"code": finding.code, "path": finding.path} for finding in pending],
        }
        print(json.dumps(safe_report, indent=2))
        return 1 if findings else 0

    scope = (
        "committed" if args.committed_tree else
        ("candidate" if args.candidate_root else ("tracked" if args.tracked_only else "prospective"))
    )

    if findings:
        for finding in findings:
            print(f"{finding.code}: {finding.path}: {finding.detail}", file=sys.stderr)
        print(
            f"publication audit: FAIL ({len(findings)} findings across {len(entries)} "
            f"{scope} files, {content_source} content)",
            file=sys.stderr,
        )
        if any(finding.code in STALE_CONTROL_CODES for finding in findings):
            print(STALE_CONTROL_FIX, file=sys.stderr)
        return 1

    waiting = len({finding.path for finding in pending})
    note = f"; {waiting} new path(s) awaiting admission, see the warnings above" if waiting else ""
    print(f"publication audit: OK ({len(entries)} {scope} files, {content_source} content{note})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
