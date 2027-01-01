#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Non-destructive full-history secret, proprietary material, and privacy audit tool for Nakagawa Recomp."""

from __future__ import annotations

import argparse
from collections.abc import Iterable, Iterator
from dataclasses import asdict, dataclass
from functools import cached_property
import json
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryFile

try:
    from .nk_core.git_isolation import isolated_git_env
    from .publication_policy import load_policy
    from .publish_audit import _guest_header_kind
except ImportError:
    from nk_core.git_isolation import isolated_git_env  # type: ignore[no-redef]
    from publication_policy import load_policy  # type: ignore[no-redef]
    from publish_audit import _guest_header_kind  # type: ignore[no-redef]

ROOT = Path(__file__).resolve().parent.parent
#: The canonical publication policy; its ``private_roots`` name the local
#: workspace roots that must never appear in published bytes or messages.
POLICY_PATH = Path("assets") / "public_source_profile.json"

HEX_16_BYTES = re.compile(r"\b[0-9a-fA-F]{32}\b")
PRIVATE_KEY_HEADER = re.compile(r"-----BEGIN (?:RSA |EC |OPENSSH |DSA )?PRIVATE KEY-----")
# GitHub classic, OAuth, user-to-server, server-to-server and refresh tokens are a
# prefix and exactly 36 characters. A real fine-grained PAT body is 82 characters
# (22, an underscore, 59) and Stripe live keys have grown past 24, so those two take a
# minimum length: a fixed count followed by \b never matches a longer real token,
# because the character after the count is also a word character.
API_TOKEN_PATTERN = re.compile(
    r"\b(?:gh[oprsu]_[a-zA-Z0-9]{36}|github_pat_[a-zA-Z0-9_]{80,}|sk_live_[a-zA-Z0-9]{24,}|AKIA[0-9A-Z]{16})\b"
)

# PRIVATE_KEY_HEADER above stays as it is because redaction wants the bare
# delimiter: if one ever reaches a finding's detail string it must be masked.
# Detection is a different question. An armour delimiter with no key body is not
# a secret, and documentation that tells a maintainer which value to paste into a
# CI secret store quotes those delimiters by design -- docs/PROVENANCE_MERGE_GATE.md
# did exactly that and failed this gate for it, with BEGIN and END on one prose
# line and no bytes between them. Requiring a real base64 body after the header
# keeps actual keys caught, since PEM, OpenSSH and encrypted forms all carry one.
# A key with a PEM header line (Proc-Type, DEK-Info) before its body is not found here, because
# that line is not base64; the Betterleaks scans find it. Only one part matches the blank lines
# before a body: when a group of their own did too, a header followed by many of them took the
# square of their number, hours for 1 MiB (#6004).
PEM_KEY_MATERIAL = re.compile(
    r"-----BEGIN (?:RSA |EC |OPENSSH |DSA |ENCRYPTED )?PRIVATE KEY-----"
    r"[^\S\n]*\n"               # end of the header line
    r"[A-Za-z0-9+/=\s]*?"       # blank lines and shorter base64 lines
    r"[A-Za-z0-9+/]{40}",       # one full-width base64 body line
)

# Sensitive local path patterns (fragmented to prevent self-match). A drive path's
# separator is one backslash or a run of them: JSON, C and Python string literals store
# each separator doubled, and that is the form a path takes in a committed manifest or
# settings file. A UNC path is matched in its plain form only, as publish_audit does:
# tracked native tests spell synthetic shares and named-pipe device paths as escaped C
# literals, and a tree that passes publish_audit must not fail the history gate for them.
WINDOWS_USER_PATH = re.compile(r"[a-zA-Z]:\\+(?:" + r"Us" + r"ers|Documents and Settings)\\+[^\s\\/]+", re.IGNORECASE)
POSIX_USER_PATH = re.compile(r"/(?:" + r"ho" + r"me|Us" + r"ers)/[^\s/]+")
MAC_USER_PATH = re.compile(r"/(?:" + r"Us" + r"ers)/[^\s/]+")
WSL_USER_PATH = re.compile(r"/mnt/[a-z]/(?:" + r"Us" + r"ers)/[^\s/]+")
UNC_PATH = re.compile(r"\\\\[a-zA-Z0-9_.-]+\\[a-zA-Z0-9_.-]+")
ONEDRIVE_PATH = re.compile(r"\bOne" + r"Drive\b(?:\s*-\s*[^/\\]+)?", re.IGNORECASE)
TEMP_PATH = re.compile(r"(?:/tm" + r"p/|/var/tm" + r"p/|[a-zA-Z]:\\+(?:[^\s\\/]+\\+)*(?:Windows\\+Te" + r"mp|AppData\\+Local\\+Te" + r"mp)\\+)[a-zA-Z0-9_.-]+", re.IGNORECASE)

# Content signatures are deliberately contextual.  Public SHA-256 values and
# ordinary PSP NIDs are allowed; the audit looks for credentials, private
# operational vocabulary, known proprietary paths, and binary file signatures.
# Keep these signatures high-confidence.  Generic checkout instructions use
# names such as ``place_game_here`` and ``oracle/`` as *absence* or routing
# examples; treating every such public placeholder as proprietary made the
# candidate audit report its own policy and documentation.  The history gate
# still catches those directories when they occur as actual historical paths
# (``FORBIDDEN_PREFIXES`` above), while content scanning is reserved for
# identifiers that denote a real title/private artifact or operational dump.
# Fragment the private-repository literal so this scanner does not report its
# own source blob as a finding.
PRIVATE_REPO_URL = re.compile(
    r"github\.com/" + r"Jstar269/" + r"nakagawa-recomp-" + r"history-private",
    re.IGNORECASE,
)
# A plain title file name (for example a data archive's name) is a publishable fact under
# the maintainer's 2026-09-25 legal posture, so it is not vocabulary here; key material
# names and private save/trace/dump evidence still are.
PRIVATE_OPERATIONAL_VOCABULARY = re.compile(
    r"(?:HST" + r"_PGD_VKEY(?:_HEX)?|"
    r"private[_ -](?:save|trace|dump)\s*(?:baseline|identity|path|location|hash|capture|evidence)\b)",
    re.IGNORECASE,
)
SUSPICIOUS_ENCODED = re.compile(r"^[A-Za-z0-9+/]{256,}={0,2}$")
#: A NUL-free blob that is not valid UTF-8 is still scanned as text when at most one
#: decoded character in this many is a replacement character (U+FFFD).
MIN_CHARACTERS_PER_REPLACEMENT = 20
REPLACEMENT_CHARACTER = chr(0xFFFD)


#: The characters outside ASCII that ``re.IGNORECASE`` matches with an ASCII letter: the dotted
#: capital and dotless small i, the long s and the Kelvin sign.
ASCII_LETTER_FORMS = (("\u0130", b"i"), ("\u0131", b"i"), ("\u017f", b"s"), ("\u212a", b"k"))


def _fold_case(data: bytes) -> bytes:
    """``data`` with every form of an ASCII letter that ``re.IGNORECASE`` accepts made lowercase."""
    folded = data.lower()
    if not folded.isascii():
        for form, letter in ASCII_LETTER_FORMS:
            folded = folded.replace(form.encode("utf-8"), letter)
    return folded


class Content:
    """The bytes of one blob or commit message, and the two forms the signatures search."""

    def __init__(self, data: bytes) -> None:
        self.data = data
        self.folded = _fold_case(data)

    @cached_property
    def text(self) -> str | None:
        """The decoded text, or None for a binary.

        Path, root, repository and vocabulary signatures are not run over binary blobs:
        replacement decoding turns random bytes (for example public lookup tables)
        into plausible path text. A NUL byte marks a blob as binary, and so do bytes
        that are not UTF-8 when they carry a binary signature or are not mostly text
        (a NUL-free lookup table decodes to a replacement character in about one
        character of seven). A control character (an ANSI colour code in a log, a
        form feed in source) or a stray byte that is not UTF-8 (a cp1252 accent) does
        not make a text binary: it is scanned, through a replacement decoding where
        needed, or a private path in a coloured log would pass the gate.
        """
        if b"\0" in self.data:
            return None
        try:
            return self.data.decode("utf-8")
        except UnicodeDecodeError:
            if _binary_magic(self.data) is not None:
                return None
            replaced = self.data.decode("utf-8", errors="replace")
            mostly_text = replaced.count(REPLACEMENT_CHARACTER) * MIN_CHARACTERS_PER_REPLACEMENT <= len(replaced)
            return replaced if mostly_text else None


class Signature:
    """A text pattern, with byte needles that rule it out without decoding or searching the text.

    Every match of the pattern must hold a match of one needle in its case-folded bytes, so
    content without a needle cannot match. That is sound because a needle names ASCII
    characters only: UTF-8, a replacement decoding and Latin-1 all keep an ASCII character as
    its own byte and never make one from other bytes, and ``_fold_case`` turns whatever a
    case-insensitive pattern accepts for an ASCII letter into that letter. A needle is
    therefore written in lowercase, leaves out line breaks, other whitespace a pattern matches
    with ``\\s`` and look-arounds, and may match more than the pattern, never less.
    """

    def __init__(self, pattern: re.Pattern[str], *needles: bytes, in_binary: bool = False) -> None:
        self.pattern = pattern
        self.needles = [re.compile(needle) for needle in needles]
        self.in_binary = in_binary

    def found_in(self, content: Content) -> bool:
        if not any(needle.search(content.folded) for needle in self.needles):
            return False
        text = content.text
        if text is None and self.in_binary:
            text = content.data.decode("latin-1")
        return text is not None and self.pattern.search(text) is not None


# Key armour and token prefixes are anchored ASCII signatures that random bytes do not
# produce, so they are searched in every blob, binary ones included.
SECRETS = (
    Signature(PEM_KEY_MATERIAL, rb"private key-----", in_binary=True),
    Signature(API_TOKEN_PATTERN, rb"gh[oprsu]_[a-z0-9]{36}", rb"github_pat_", rb"sk_live_", rb"akia[0-9a-z]{16}",
              in_binary=True),
)
# A user, share, cloud-folder or temp path. POSIX_USER_PATH also matches wherever
# MAC_USER_PATH or WSL_USER_PATH would (each of their matches contains a macOS user-folder
# segment that POSIX_USER_PATH covers), so those two are not searched again.
LOCAL_PATHS = (
    Signature(WINDOWS_USER_PATH, rb"\\us" + rb"ers\\", rb"\\documents and settings\\"),
    Signature(POSIX_USER_PATH, rb"/ho" + rb"me/", rb"/us" + rb"ers/"),
    Signature(UNC_PATH, rb"\\\\[a-z0-9_.-]+\\"),
    Signature(ONEDRIVE_PATH, rb"one" + rb"drive"),
    Signature(TEMP_PATH, rb"/tm" + rb"p/", rb"\\te" + rb"mp\\"),
)
PRIVATE_REPO = Signature(PRIVATE_REPO_URL, rb"history-private")
PRIVATE_VOCABULARY = Signature(PRIVATE_OPERATIONAL_VOCABULARY, rb"pgd_vkey", rb"private[_ -](?:save|trace|dump)")

#: A printable ASCII character that neither base64 nor whitespace holds. Content with one is
#: not an encoded payload; ordinary text shows one within a few bytes.
NOT_BASE64 = re.compile(rb"[!-*,-.:-<>-@\[-`{-~]")

FORBIDDEN_EXTENSIONS = {
    ".at3", ".bin", ".chd", ".cso", ".dax", ".dmp", ".edat", ".elf", ".gim",
    ".iso", ".nkcap", ".pbp", ".pmf", ".prx", ".psar", ".psess", ".sfo", ".sqlite", ".trace", ".vag",
    ".zso",
}

FORBIDDEN_NAMES = {
    "reference_hashes.json", "vfpu_words.txt", "vfpu_words_local.txt",
    "nidseq_mine.txt", "pgd_keys.txt"
}

# keys/ holds a user's local KIRK/amctrl constants (.gitignore; AGENTS.md section 5),
# so nothing under it is ever public.
FORBIDDEN_PREFIXES = (
    "build/", "docs/opengrip_ref/", "fs/", "keys/", "logs/", "memstick/", "opengrip_ref/",
    "OpenGrip_For_Inspiration/", "oracle/", "original_game/", "place_game_here/",
    "third_party/ghidra/exports/", "third_party/ghidra/projects/"
)


@dataclass(frozen=True)
class HistoryFinding:
    category: str  # DEFINITE_SECRET, POSSIBLE_CREDENTIAL, PROPRIETARY_ARTIFACT, PRIVACY_METADATA, FALSE_POSITIVE, UNREACHABLE_OBJECT
    code: str
    commit: str
    path: str
    detail: str

    def to_dict(self, redact: bool = True) -> dict:
        d = asdict(self)
        prefix, separator, object_id = self.commit.rpartition(":")
        d["commit"] = prefix + separator + object_id[:12]
        if redact:
            # Mask any accidental sensitive fragments in detail
            detail = d["detail"]
            detail = HEX_16_BYTES.sub("[REDACTED_HEX_KEY]", detail)
            detail = PRIVATE_KEY_HEADER.sub("[REDACTED_PRIVATE_KEY_HEADER]", detail)
            detail = API_TOKEN_PATTERN.sub("[REDACTED_API_TOKEN]", detail)
            d["detail"] = detail
        return d


def _git(cmd: list[str], repo_root: Path = ROOT) -> str:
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


def _object_listing(repo_root: Path) -> list[str]:
    """The id of every object that a ref reaches, from one ``rev-list``.

    Git can print a path beside an id, but only one of a file's paths, and that one ends at a line break.
    ``_path_listing`` has them all.
    """
    return _git(["rev-list", "--objects", "--no-object-names", "--all"], repo_root=repo_root).split()


#: A gitlink (submodule) entry names a commit, not a blob.
GITLINK_MODE = "160000"


def _ref_trees(repo_root: Path) -> list[str]:
    """Every tree that a ref names, straight or through tags. No commit has to hold it."""
    targets = _git(["for-each-ref", "--format=%(objectname)^{}"], repo_root=repo_root).split()
    return list(dict.fromkeys(object_id for object_id, kind, _size in _objects(repo_root, targets) if kind == "tree"))


def _path_listing(repo_root: Path) -> list[tuple[str, str, str]]:
    """Every ``(mode, object id, path)`` entry of the commits' trees, then of the trees refs name, each once.

    The bytes of a blob may sit at several paths, and each of them counts. Every entry of a
    reachable commit's tree is either new against the commit's first parent or already in
    that parent's tree, and a root commit adds its whole tree; so the first-parent raw diffs
    of all reachable commits name every ``(path, object)`` pair at least once.
    """
    output = _git(
        ["log", "--all", "--root", "--diff-merges=first-parent", "--raw", "--no-renames",
         "--no-abbrev", "-z", "--format=", "--ignore-submodules=none"],  # .gitmodules can ask to hide a gitlink
        repo_root=repo_root,
    )
    entries: dict[tuple[str, str], str] = {}
    tokens = output.split("\0")
    index = 0
    while index < len(tokens):
        header = tokens[index].lstrip("\n")
        index += 1
        if not header.startswith(":"):
            continue
        if index >= len(tokens):
            raise RuntimeError(f"git log --raw: entry without a path: {header!r}")
        path = tokens[index]
        index += 1
        fields = header[1:].split()
        if len(fields) != 5:
            raise RuntimeError(f"git log --raw: malformed entry header {header!r}")
        _, new_mode, _, new_id, _status = fields
        if set(new_id) == {"0"}:
            continue  # a deletion: the old entry was introduced, and listed, earlier
        entries.setdefault((new_id, path), new_mode)
    for tree in _ref_trees(repo_root):
        for entry in _git(["ls-tree", "-r", "-z", "--full-tree", tree], repo_root=repo_root).split("\0")[:-1]:
            header, _, path = entry.partition("\t")
            mode, _kind, object_id = header.split()
            entries.setdefault((object_id, path), mode)
    return [(mode, object_id, path) for (object_id, path), mode in entries.items()]


def get_repository_baseline(repo_root: Path = ROOT, raw_objects: list[str] | None = None) -> dict:
    commit_count = int(_git(["rev-list", "--count", "--all"], repo_root=repo_root).strip())
    if raw_objects is None:
        raw_objects = _object_listing(repo_root)
    ref_list = _git(["for-each-ref"], repo_root=repo_root).split("\n")[:-1]  # a name may hold U+2028
    try:
        main_sha = _git(["rev-parse", "refs/remotes/origin/main"], repo_root=repo_root).strip()
    except Exception:
        try:
            main_sha = _git(["rev-parse", "HEAD"], repo_root=repo_root).strip()
        except Exception:
            main_sha = "unknown"

    return {
        "git_commit_main": main_sha,
        "total_commits": commit_count,
        "total_objects": len(raw_objects),
        "total_refs": len(ref_list),
        "ref_sample": ref_list[:15],
    }


def _path_finding_id(obj_sha: str, mode: str) -> str:
    """The identity a path finding reports for its object.

    The tree mode distinguishes a gitlink's commit from a blob. Keep the full
    id for review and shorten it only when writing the report.
    """
    return obj_sha if mode == GITLINK_MODE else "blob:" + obj_sha


def audit_history_tree_paths(repo_root: Path = ROOT,
                             path_entries: list[tuple[str, str, str]] | None = None) -> list[HistoryFinding]:
    """Pass 1: Audit the path of every file in the trees of the reachable commits and of the refs."""
    findings: list[HistoryFinding] = []
    if path_entries is None:
        path_entries = _path_listing(repo_root)

    for mode, obj_sha, rel_path in path_entries:
        rel_path_clean = rel_path
        while rel_path_clean.startswith("./"):
            rel_path_clean = rel_path_clean[2:]
        lower_p = rel_path_clean.lower()

        # Check forbidden prefixes
        for prefix in FORBIDDEN_PREFIXES:
            if lower_p.startswith(prefix.lower()):
                findings.append(HistoryFinding(
                    category="PROPRIETARY_ARTIFACT",
                    code="HISTORICAL_PATH_PREFIX",
                    commit=_path_finding_id(obj_sha, mode),
                    path=rel_path_clean,
                    detail=f"Reachable historical object under private/proprietary prefix '{prefix}'",
                ))
                break

        # Check forbidden names
        name = Path(rel_path_clean).name
        if name.lower() in FORBIDDEN_NAMES:  # every entry is lowercase
            findings.append(HistoryFinding(
                category="PROPRIETARY_ARTIFACT",
                code="HISTORICAL_GAME_ARTIFACT",
                commit=_path_finding_id(obj_sha, mode),
                path=rel_path_clean,
                detail=f"Reachable historical game-derived file '{name}'",
            ))

        # Check forbidden extensions
        ext = Path(rel_path_clean).suffix.lower()
        if ext in FORBIDDEN_EXTENSIONS:
            findings.append(HistoryFinding(
                category="PROPRIETARY_ARTIFACT",
                code="HISTORICAL_PROHIBITED_EXTENSION",
                commit=_path_finding_id(obj_sha, mode),
                path=rel_path_clean,
                detail=f"Reachable historical blob with prohibited binary extension '{ext}'",
            ))

    return findings


#: The path of a blob that only a ref names: no tree holds it.
NO_TREE_PATH = "<no_path>"


def _objects(repo_root: Path, names: list[str]) -> list[tuple[str, str, int]]:
    """Id, type and size of the object each of ``names`` stands for, from one ``cat-file --batch-check``.

    A reachable object git cannot read (a corrupt loose object or pack, a promisor object
    absent from a partial clone) is reported as ``missing`` with exit status 0. The audit
    raises on it, and on any name without its line: an object it cannot read is an object
    it has not scanned, so the gate must not report OK.
    """
    if not names:
        return []
    proc = subprocess.run(
        ["git", "cat-file", "--batch-check"], cwd=repo_root,
        env=isolated_git_env(root=repo_root),
        input=("".join(f"{name}\n" for name in names)).encode("ascii"),
        capture_output=True, check=False,
    )
    if proc.returncode != 0:
        err = proc.stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"git cat-file --batch-check failed: {err}")
    lines = proc.stdout.decode("ascii", errors="replace").splitlines()
    if len(lines) != len(names):
        raise RuntimeError(f"git cat-file --batch-check answered {len(lines)} of {len(names)} objects")
    objects: list[tuple[str, str, int]] = []
    for name, line in zip(names, lines, strict=True):
        fields = line.split()
        if len(fields) != 3 or not fields[2].isdigit():
            raise RuntimeError(f"reachable object {name} cannot be read: {line.strip()!r}")
        objects.append((fields[0], fields[1], int(fields[2])))
    return objects


def _object_info(repo_root: Path, ids: list[str]) -> dict[str, tuple[str, int]]:
    """Type and size of every object in ``ids``."""
    return {object_id: (kind, size) for object_id, kind, size in _objects(repo_root, ids)}


def _reachable_blob_ids(repo_root: Path,
                        raw_objects: list[str] | None = None,
                        object_info: dict[str, tuple[str, int]] | None = None,
                        path_entries: list[tuple[str, str, str]] | None = None) -> dict[str, str]:
    """Each reachable blob once, with the first path that ``_path_listing`` has for it."""
    if raw_objects is None:
        raw_objects = _object_listing(repo_root)
    if object_info is None:
        object_info = _object_info(repo_root, raw_objects)
    if path_entries is None:
        path_entries = _path_listing(repo_root)
    paths: dict[str, str] = {}
    for _mode, object_id, path in path_entries:
        paths.setdefault(object_id, path)
    return {object_id: paths.get(object_id, NO_TREE_PATH)
            for object_id in raw_objects if object_info[object_id][0] == "blob"}


def _binary_magic(data: bytes) -> str | None:
    guest = _guest_header_kind(data)
    if guest:
        return guest
    if data.startswith(b"\x7fELF"):
        return "ELF executable"
    if data[4:8] == b"PGF0" or data.startswith((b"PGF0", b"\0PGF")):
        return "PSP PGF font"
    if data.startswith((b"\x03\x02\x23\x07", b"\x07\x23\x02\x03")):
        return "SPIR-V shader bytecode"
    if len(data) >= 0x8006 and data[0x8001:0x8006] == b"CD001":
        return "ISO9660 image"
    return None


def _read_blobs(repo_root: Path, blobs: dict[str, str]) -> Iterator[tuple[str, str, bytes]]:
    """Yield ``(object id, path, bytes)`` for every blob, or raise if git could not read all.

    ``git cat-file --batch`` that dies partway (a corrupt object, a failed pack read)
    leaves short output. A scan that stopped there and reported OK would pass a history it
    never read, so the exit status, every header and every byte count are checked.
    """
    # Use files for requests and diagnostics so neither can fill a pipe while
    # Git is writing an object. Only one blob is read from stdout at a time.
    with TemporaryFile() as requests, TemporaryFile() as errors:
        for object_id in blobs:
            requests.write(f"{object_id}\n".encode("ascii"))
        requests.seek(0)
        with subprocess.Popen(
            ["git", "cat-file", "--batch"], cwd=repo_root,
            env=isolated_git_env(root=repo_root),
            stdin=requests, stdout=subprocess.PIPE, stderr=errors,
        ) as proc:
            output = proc.stdout
            assert output is not None
            try:
                for object_id, path in blobs.items():
                    # Git's header holds an object ID, a type and a decimal size.
                    header = output.readline(256)
                    fields = header.split()
                    if (not header.endswith(b"\n") or len(fields) != 3 or fields[0] != object_id.encode("ascii")
                            or fields[1] != b"blob" or not fields[2].isdigit()):
                        raise RuntimeError(f"git cat-file --batch did not return blob {object_id}: {header.rstrip()!r}")
                    size = int(fields[2])
                    try:
                        data = output.read(size)
                    except OverflowError as exc:
                        raise RuntimeError(f"git cat-file --batch returned an invalid size for {object_id}") from exc
                    if len(data) != size:
                        raise RuntimeError(f"git cat-file --batch returned {len(data)} of {size} bytes of {object_id}")
                    if output.read(1) != b"\n":
                        raise RuntimeError(f"git cat-file --batch omitted the separator after blob {object_id}")
                    yield object_id, path, data
                if output.read(1):
                    raise RuntimeError("git cat-file --batch returned output past the last requested blob")
                if proc.wait() != 0:
                    errors.seek(0)
                    err = errors.read().decode("utf-8", errors="replace").strip()
                    raise RuntimeError(f"git cat-file --batch failed: {err}")
            finally:
                # A malformed response or an abandoned iterator can leave Git
                # writing to our pipe. Stop it before the process context waits.
                if proc.poll() is None:
                    proc.kill()


def _has_any(signatures: Iterable[Signature], content: Content) -> bool:
    return any(signature.found_in(content) for signature in signatures)


def private_root_signatures(roots: tuple[str, ...]) -> list[Signature]:
    """One case-insensitive signature per distinct private root, in every separator form.

    A root's slash and backslash spellings are one root: each separator matches a slash or a
    run of backslashes (the doubled form JSON, C and Python literals store). The root must
    stand alone, so an escaped newline in source such as ``spec:`` + backslash + ``nkind``,
    or a longer name that only starts with the root, is not a match.
    """
    separator = r"(?:/|\\+)"
    signatures: dict[str, Signature] = {}
    for root in roots:
        parts = [part for part in re.split(r"[\\/]+", root) if part]
        if not parts:
            continue
        body = separator.join(re.escape(part) for part in parts)
        # A letter outside ASCII has case forms that _fold_case does not know: no needle then.
        needle = separator.join(re.escape(part.lower()) for part in parts) if root.isascii() else ""
        body = (separator if root[0] in "/\\" else r"(?<![A-Za-z0-9_])") + body + r"(?![A-Za-z0-9_])"
        signatures.setdefault(body, Signature(re.compile(body, re.IGNORECASE), needle.encode("ascii")))
    return list(signatures.values())


def audit_history_blob_contents(repo_root: Path = ROOT,
                                raw_objects: list[str] | None = None,
                                private_roots: tuple[str, ...] | None = None,
                                object_info: dict[str, tuple[str, int]] | None = None,
                                path_entries: list[tuple[str, str, str]] | None = None) -> list[HistoryFinding]:
    """Pass 2: scan every reachable blob's content once, not just its path.

    ``private_roots`` defaults to the canonical policy's; the policy file itself is the
    one blob allowed to name them.
    """
    findings: list[HistoryFinding] = []
    roots = policy_private_roots(repo_root) if private_roots is None else private_roots
    root_signatures = private_root_signatures(roots)
    policy_path = POLICY_PATH.as_posix()
    blobs = _reachable_blob_ids(repo_root, raw_objects, object_info, path_entries)
    if not blobs:
        return findings
    for object_id, path, data in _read_blobs(repo_root, blobs):
        commit = f"blob:{object_id}"
        magic = _binary_magic(data)
        content = Content(data)
        if _has_any(SECRETS, content):
            findings.append(HistoryFinding("DEFINITE_SECRET", "HISTORICAL_BLOB_SECRET", commit, path,
                                           "reachable blob contains a private-key or API-token signature [REDACTED]"))
        if _has_any(LOCAL_PATHS, content):
            findings.append(HistoryFinding("PRIVACY_METADATA", "HISTORICAL_BLOB_LOCAL_PATH", commit, path,
                                           "reachable blob contains a private local path [REDACTED]"))
        if path != policy_path and _has_any(root_signatures, content):
            findings.append(HistoryFinding("PRIVACY_METADATA", "HISTORICAL_BLOB_PRIVATE_ROOT", commit, path,
                                           "reachable blob names a configured private root [REDACTED]"))
        if PRIVATE_REPO.found_in(content):
            findings.append(HistoryFinding("PRIVACY_METADATA", "HISTORICAL_BLOB_PRIVATE_REPO", commit, path,
                                           "reachable blob names a private repository [REDACTED]"))
        if PRIVATE_VOCABULARY.found_in(content):
            findings.append(HistoryFinding("PROPRIETARY_ARTIFACT", "HISTORICAL_BLOB_PRIVATE_VOCABULARY", commit, path,
                                           "reachable blob contains private/game-derived operational vocabulary [REDACTED]"))
        if magic:
            findings.append(HistoryFinding("PROPRIETARY_ARTIFACT", "HISTORICAL_BLOB_MAGIC", commit, path,
                                           f"reachable blob contains forbidden/proprietary magic: {magic}"))
        # Base64 tools wrap their output (76 columns for MIME and encodebytes), so the
        # payload is matched with its line breaks and other whitespace removed.
        if (len(data) >= 1024 * 1024 and not NOT_BASE64.search(data) and content.text is not None
                and SUSPICIOUS_ENCODED.fullmatch("".join(content.text.split()))):
            findings.append(HistoryFinding("PROPRIETARY_ARTIFACT", "HISTORICAL_BLOB_ENCODED_PAYLOAD", commit, path,
                                           "large reachable blob is a suspicious encoded payload"))
    return findings


def policy_private_roots(repo_root: Path = ROOT) -> tuple[str, ...]:
    """Return the canonical policy's ``private_roots``; a repository without a policy has none.

    A policy that exists but cannot be loaded raises ``PolicyError``: the audit fails
    closed rather than silently scanning without the deny-list.
    """
    path = repo_root / POLICY_PATH
    if not path.is_file():
        return ()
    return load_policy(path).private_roots


def audit_history_commit_metadata(repo_root: Path = ROOT,
                                  private_roots: tuple[str, ...] | None = None) -> list[HistoryFinding]:
    """Pass 2: audit every reachable commit's full message, not only its subject.

    A squash merge writes the pull-request body into the message, and a body line
    naming a local path reaches public history as surely as a subject does.
    """
    findings: list[HistoryFinding] = []
    roots = policy_private_roots(repo_root) if private_roots is None else private_roots
    roots_lower = [root.lower() for root in roots if root]
    log_output = _git(["log", "--all", "-z", "--format=%H%x1f%B"], repo_root=repo_root)

    for record in log_output.split("\0"):
        commit_sha, separator, message = record.strip("\n").partition("\x1f")
        if not separator:
            continue
        commit_id = commit_sha
        message_lower = message.lower()
        content = Content(message.encode("utf-8"))

        # The same local-path, repository and vocabulary signatures as the blob pass: a
        # squash merge copies a pull-request body into history as surely as a file.
        if _has_any(LOCAL_PATHS, content):
            findings.append(HistoryFinding(
                category="PRIVACY_METADATA",
                code="COMMIT_LOG_LOCAL_PATH",
                commit=commit_id,
                path="<commit_message>",
                detail="Commit message contains local path or directory fragment",
            ))

        if PRIVATE_REPO.found_in(content):
            findings.append(HistoryFinding(
                category="PRIVACY_METADATA",
                code="COMMIT_LOG_PRIVATE_REPO",
                commit=commit_id,
                path="<commit_message>",
                detail="Commit message names a private repository [REDACTED]",
            ))

        if PRIVATE_VOCABULARY.found_in(content):
            findings.append(HistoryFinding(
                category="PROPRIETARY_ARTIFACT",
                code="COMMIT_LOG_PRIVATE_VOCABULARY",
                commit=commit_id,
                path="<commit_message>",
                detail="Commit message contains private/game-derived operational vocabulary [REDACTED]",
            ))

        if any(root in message_lower for root in roots_lower):
            findings.append(HistoryFinding(
                category="PRIVACY_METADATA",
                code="COMMIT_LOG_PRIVATE_ROOT",
                commit=commit_id,
                path="<commit_message>",
                detail="Commit message names a configured private root [REDACTED]",
            ))

        if _has_any(SECRETS, content):
            findings.append(HistoryFinding(
                category="DEFINITE_SECRET",
                code="COMMIT_LOG_SECRET",
                commit=commit_id,
                path="<commit_message>",
                detail="Commit message contains private key or API token literal [REDACTED]",
            ))

    return findings


def audit_large_blobs(repo_root: Path = ROOT, size_threshold: int = 500 * 1024,
                      raw_objects: list[str] | None = None,
                      object_info: dict[str, tuple[str, int]] | None = None,
                      path_entries: list[tuple[str, str, str]] | None = None) -> list[dict]:
    """Pass 3: Inventory large objects in history packfiles.

    ``object_info`` is the report's one ``cat-file --batch-check`` answer for the same
    listing; without it this pass asks git itself.
    """
    if raw_objects is None:
        raw_objects = _object_listing(repo_root)
    if object_info is None:
        # The same checked batch-check as the other passes: a git failure or an object it
        # cannot read raises instead of reporting no large blobs.
        object_info = _object_info(repo_root, raw_objects)

    large_blobs = [
        {"sha": sha, "size": object_info[sha][1], "path": path}
        for sha, path in _reachable_blob_ids(repo_root, raw_objects, object_info, path_entries).items()
        if object_info[sha][1] >= size_threshold
    ]
    return sorted(large_blobs, key=lambda b: b["size"], reverse=True)


REVIEWED_FINDINGS_PATH = ROOT / "assets" / "history_audit_reviewed.json"


def load_reviewed_findings(path: Path = REVIEWED_FINDINGS_PATH) -> list[dict]:
    """Maintainer-reviewed historical findings: an exact (blob or commit, code, path) triple each.

    A blob id names immutable content and a commit id names an immutable message, so
    an entry can never excuse different bytes; any new blob or commit with the same
    problem is still a finding. Each entry names exactly one of ``blob`` and
    ``commit`` and must say why it was accepted. A malformed file fails closed.
    """
    if not path.exists():
        return []
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or data.get("schema_version") != 1:
        raise ValueError(f"{path}: expected schema_version 1")
    entries = data.get("reviewed")
    if not isinstance(entries, list):
        raise ValueError(f"{path}: 'reviewed' must be a list")
    for index, entry in enumerate(entries):
        if not isinstance(entry, dict):
            raise ValueError(f"{path}: reviewed[{index}] must be an object")
        kinds = [key for key in ("blob", "commit") if key in entry]
        if len(kinds) != 1:
            raise ValueError(f"{path}: reviewed[{index}] must name exactly one of 'blob' or 'commit'")
        object_id = entry[kinds[0]]
        if not isinstance(object_id, str) or not re.fullmatch(r"[0-9a-f]{40}", object_id):
            raise ValueError(f"{path}: reviewed[{index}].{kinds[0]} must be a full 40-hex {kinds[0]} id")
        for key in ("code", "path", "reason"):
            if not isinstance(entry.get(key), str) or not entry[key].strip():
                raise ValueError(f"{path}: reviewed[{index}].{key} must be a non-empty string")
    return entries


def _is_reviewed(finding: HistoryFinding, reviewed: list[dict]) -> dict | None:
    for entry in reviewed:
        if finding.code != entry["code"] or finding.path != entry["path"]:
            continue
        if "blob" in entry and finding.commit == "blob:" + entry["blob"]:
            return entry
        if "commit" in entry and finding.commit == entry["commit"]:
            return entry
    return None


def generate_full_history_audit_report(repo_root: Path = ROOT,
                                       reviewed_path: Path = REVIEWED_FINDINGS_PATH) -> dict:
    # Each listing walks the whole history, so the passes share one of each: the object ids, their
    # types and sizes, and the paths.
    raw_objects = _object_listing(repo_root)
    object_info = _object_info(repo_root, raw_objects)
    path_entries = _path_listing(repo_root)
    baseline = get_repository_baseline(repo_root, raw_objects)
    tree_findings = audit_history_tree_paths(repo_root, path_entries)
    metadata_findings = audit_history_commit_metadata(repo_root)
    blob_findings = audit_history_blob_contents(repo_root, raw_objects, object_info=object_info,
                                                path_entries=path_entries)
    large_blobs = audit_large_blobs(repo_root, raw_objects=raw_objects, object_info=object_info,
                                    path_entries=path_entries)
    reviewed = load_reviewed_findings(reviewed_path)

    all_findings: list[HistoryFinding] = []
    reviewed_findings: list[dict] = []
    for finding in tree_findings + metadata_findings + blob_findings:
        entry = _is_reviewed(finding, reviewed)
        if entry is None:
            all_findings.append(finding)
        else:
            reviewed_findings.append({**finding.to_dict(redact=True), "reason": entry["reason"]})

    category_counts: dict[str, int] = {}
    for f in all_findings:
        category_counts[f.category] = category_counts.get(f.category, 0) + 1

    return {
        "status": "FAIL" if all_findings else "OK",
        "baseline": baseline,
        "summary": {
            "total_findings": len(all_findings),
            "category_counts": category_counts,
            "large_blobs_over_500kb": len(large_blobs),
            "reviewed_findings": len(reviewed_findings),
        },
        "reviewed_findings": reviewed_findings,
        "large_blobs": large_blobs[:10],  # Top 10 largest blobs
        "findings": [f.to_dict(redact=True) for f in all_findings],
        # Last, and only after every pass: tools/build_public_export.py takes no report without it.
        "complete": True,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--json", action="store_true", help="Print JSON report to stdout")
    parser.add_argument("--out", type=Path, help="Write publication-safe audit JSON report to path")
    args = parser.parse_args(argv)

    report = generate_full_history_audit_report(ROOT)

    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"Wrote publication-safe full-history audit report to {args.out}")

    if args.json:
        print(json.dumps(report, indent=2))
        return 1 if report["summary"]["total_findings"] > 0 else 0

    print("=======================================================")
    print(" Nakagawa Recomp Full-History Non-Destructive Audit")
    print("=======================================================")
    print(f"Reachable Commits: {report['baseline']['total_commits']}")
    print(f"Reachable Objects: {report['baseline']['total_objects']}")
    print(f"Reachable Refs:    {report['baseline']['total_refs']}")
    print(f"Status:            {report['status']}")
    print(f"Total Findings:    {report['summary']['total_findings']}")
    print(f"Reviewed (accepted historical blobs): {report['summary']['reviewed_findings']}")
    print("Category Breakdown:")
    for cat, count in report['summary']['category_counts'].items():
        print(f"  - {cat}: {count}")

    if report["findings"]:
        print("\nFindings Summary:")
        for f in report["findings"]:
            print(f"  [{f['category']}] {f['code']}: {f['path']} ({f['commit']}) - {f['detail']}")
        return 1

    print("\nFull-history audit: OK (0 sensitive findings across all reachable commits & objects)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
