# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The public PSP homebrew corpus (#2144): load, validate, and check it against its pins.

The corpus lists open-source PSPSDK sample programs. Their sources are not copied into
this repository: they ship in the PSPDEV release archive that ``assets/upstream/pspdev.lock.json``
pins by SHA-256, and each file is named here by the Git blob SHA-1 it has at one exact PSPSDK
commit. ``verify_sources`` recomputes those blob IDs from an installed PSPDEV, so a PSPDEV that
carries different sources than the pin is reported, never used silently. A program with
``"source": "project"`` is this project's own: its files stand beside ``corpus.json``, and only
the libraries it links come from the PSPDEV.

Build one guest ELF from an installed copy of the locked PSPDEV release:

    python tools/homebrew_corpus.py build gu-cube --pspdev /usr/local/pspdev --out build/cube.elf

The command runs the sample Makefile offline from pinned copies in a temporary tree.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path
from typing import Any, NoReturn, TypeGuard

ROOT = Path(__file__).resolve().parent.parent
CORPUS_PATH = ROOT / "tests" / "fixtures" / "homebrew_corpus" / "corpus.json"
PSPDEV_LOCK_PATH = ROOT / "assets" / "upstream" / "pspdev.lock.json"

#: Licences GPL-3.0-or-later can take in (AGENTS.md Section 4); the corpus admits only these.
COMPATIBLE_LICENSES = frozenset({"BSD-3-Clause", "BSD-2-Clause", "MIT", "Apache-2.0", "Zlib", "CC0-1.0", "Unlicense"})
MIN_PROGRAMS = 3
#: A program's ``source`` when its files are tracked beside the corpus file.
PROJECT_SOURCE = "project"

_SHA1 = re.compile(r"[0-9a-f]{40}")
_SHA256 = re.compile(r"[0-9a-f]{64}")
_ID = re.compile(r"[a-z0-9]+(-[a-z0-9]+)*")
_TARGET = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]*")


class CorpusError(ValueError):
    """The corpus file is malformed, unpinned, or disagrees with the PSPDEV lock."""


def load_corpus(path: Path = CORPUS_PATH) -> dict[str, Any]:
    corpus: dict[str, Any] = json.loads(path.read_text(encoding="utf-8"))
    return corpus


def git_blob_sha1(data: bytes) -> str:
    """The Git object ID of a file's bytes: sha1 of ``blob <size>``, a NUL byte, then the bytes."""
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()  # noqa: S324 (a Git ID, not security)


def _fail(message: str) -> NoReturn:
    raise CorpusError(message)


def _is_contained_relative(path: object) -> TypeGuard[str]:
    """Whether ``path`` is a plain relative POSIX path that cannot leave the folder it is joined to.

    Every ``/``-separated part must be a real name: no empty part (a leading ``/`` or a
    doubled one), no ``.`` or ``..``. A backslash or a ``:`` is refused outright, because
    Windows reads them as a separator or a drive and would join the path outside the root.
    """
    if not isinstance(path, str) or not path or "\\" in path or ":" in path:
        return False
    return all(part not in ("", ".", "..") for part in path.split("/"))


def _check_file_entry(program_id: str, entry: dict[str, Any], seen: set[str], *, project: bool = False) -> None:
    path = entry.get("path")
    if not _is_contained_relative(path):
        _fail(f"{program_id}: a file path must be relative and stay inside the samples root: {path!r}")
    if path in seen:
        _fail(f"{program_id}: {path} is listed twice")
    seen.add(path)
    if project:
        if set(entry) != {"path"}:
            _fail(f"{program_id}: {path} is tracked here, so its path is all the corpus says of it")
        return
    if not _SHA1.fullmatch(str(entry.get("git_blob_sha1", ""))):
        _fail(f"{program_id}: {path} has no 40-hex git_blob_sha1")
    upstream = entry.get("upstream_path")
    if not _is_contained_relative(upstream) or not upstream.startswith("src/samples/"):
        _fail(f"{program_id}: {path} must name its upstream path under src/samples/")


def validate(corpus: dict[str, Any], lock: dict[str, Any] | None = None) -> None:
    """Raise CorpusError unless the corpus is complete, pinned and licence-compatible."""
    if corpus.get("schema_version") != 1:
        _fail("schema_version must be 1")
    source = corpus.get("source", {})
    if source.get("license_expression") not in COMPATIBLE_LICENSES:
        _fail(f"licence {source.get('license_expression')!r} is not GPL-3.0-or-later compatible")
    if not _SHA1.fullmatch(str(source.get("commit", ""))):
        _fail("source.commit must be an exact 40-hex revision, never a branch or tag")
    if not _SHA1.fullmatch(str(source.get("license_blob_sha1", ""))):
        _fail("source.license_blob_sha1 is missing")
    delivery = source.get("delivery", {})
    if not _SHA256.fullmatch(str(delivery.get("archive_sha256", ""))):
        _fail("source.delivery.archive_sha256 is missing")

    if lock is None:
        lock = json.loads(PSPDEV_LOCK_PATH.read_text(encoding="utf-8"))
    pinned = lock["components"]["pspsdk"]
    if source["commit"] != pinned["commit"]:
        _fail(f"corpus pins PSPSDK {source['commit']}, the PSPDEV lock pins {pinned['commit']}")
    if source["license_expression"] != pinned["license_expression"]:
        _fail("corpus licence differs from the licence the PSPDEV lock records for PSPSDK")
    dist = lock["distribution"]
    if delivery.get("archive_sha256") != dist["archive_sha256"] or delivery.get("release") != dist["release"]:
        _fail("corpus delivery differs from the release and SHA-256 the PSPDEV lock pins")

    vocabulary = set(corpus.get("check_vocabulary", []))
    statuses = set(corpus.get("statuses", []))
    programs = corpus.get("programs", [])
    if len(programs) < MIN_PROGRAMS:
        _fail(f"the corpus needs at least {MIN_PROGRAMS} programs, it has {len(programs)}")
    ids: set[str] = set()
    for program in programs:
        program_id = program.get("id", "")
        if not isinstance(program_id, str) or not _ID.fullmatch(program_id) or program_id in ids:
            _fail(f"program id {program_id!r} is malformed or repeated")
        ids.add(program_id)
        project = program.get("source") == PROJECT_SOURCE
        if "source" in program and not project:
            _fail(f"{program_id}: source must be {PROJECT_SOURCE!r}, or left out for a pinned PSPSDK sample")
        seen: set[str] = set()
        for entry in program.get("files", []) + program.get("shared_files", []):
            _check_file_entry(program_id, entry, seen, project=project)
        sample_dir = program.get("sample_dir")
        if not isinstance(sample_dir, str) or not sample_dir:
            _fail(f"{program_id}: sample_dir is required")
        if not _is_contained_relative(sample_dir):
            _fail(f"{program_id}: sample_dir must be relative and stay inside the samples root: {sample_dir!r}")
        if f"{sample_dir}/Makefile" not in seen:
            _fail(f"{program_id}: the program's Makefile is not pinned")
        if not program.get("copyright") or not program.get("title"):
            _fail(f"{program_id}: title and copyright holders are required")
        target = program.get("target")
        if not isinstance(target, str) or not _TARGET.fullmatch(target):
            _fail(f"{program_id}: target must be a plain filename stem")
        checks = program.get("smoke_checks", [])
        if "first_frame" not in checks or not set(checks) <= vocabulary:
            _fail(f"{program_id}: smoke_checks must include first_frame and use only the vocabulary")
        expected = program.get("expected", {})
        status = expected.get("status")
        if status not in statuses:
            _fail(f"{program_id}: expected.status {status!r} is not one of {sorted(statuses)}")
        if status == "PASS":
            _fail(f"{program_id}: PASS is refused: the corpus schema has no evidence field yet and every result "
                  "stays UNMEASURED until a smoke run has measured it")
        if "evidence" in expected:
            _fail(f"{program_id}: expected.evidence is refused on {status}: only a measured PASS can carry evidence")
        issue = expected.get("issue")
        if status == "KNOWN_FAIL" and not (type(issue) is int and issue > 0):
            _fail(f"{program_id}: KNOWN_FAIL needs the number of the issue that tracks it")


def _pinned_source(entry: dict[str, Any], samples_root: Path) -> bytes:
    path = entry["path"]
    if not _is_contained_relative(path):
        _fail(f"{path!r}: not a relative path inside the samples root")
    source = (samples_root / path).resolve()
    if not source.is_relative_to(samples_root):
        _fail(f"{path}: resolves outside the samples root")
    if not source.is_file():
        _fail(f"{path}: missing under {samples_root}")
    data = source.read_bytes()
    actual = git_blob_sha1(data)
    if actual != entry["git_blob_sha1"]:
        _fail(f"{path}: blob {actual}, pinned {entry['git_blob_sha1']}")
    return data


def verify_sources(corpus: dict[str, Any], samples_root: Path) -> list[str]:
    """Recompute every pinned file's Git blob ID under ``samples_root``; return the differences."""
    root = samples_root.resolve()
    differences: list[str] = []
    for program in corpus["programs"]:
        if program.get("source") == PROJECT_SOURCE:
            continue
        for entry in program["files"] + program["shared_files"]:
            try:
                _pinned_source(entry, root)
            except CorpusError as error:
                differences.append(str(error))
    return differences


def build_program(program_id: str, pspdev: Path, out: Path) -> None:
    """Build a corpus program's guest ELF in scratch and write it to a new output file."""
    corpus = load_corpus()
    validate(corpus)
    program = next((item for item in corpus["programs"] if item["id"] == program_id), None)
    if program is None:
        _fail(f"unknown corpus program: {program_id}")

    pspdev = pspdev.resolve()
    samples_root = (pspdev / corpus["source"]["delivery"]["samples_root"]).resolve()
    env = dict(os.environ, PSPDEV=str(pspdev), PATH=str(pspdev / "bin") + os.pathsep + os.environ.get("PATH", ""))
    for key in ("MAKEFLAGS", "GNUMAKEFLAGS", "MFLAGS", "MAKEFILES"):
        env.pop(key, None)
    target = program["target"] + ".elf"
    for tool in ("psp-gcc", "psp-config"):
        if not (pspdev / "bin" / tool).is_file():
            _fail(f"PSPDEV installation is missing bin/{tool}")
    with tempfile.TemporaryDirectory(prefix="nk-homebrew-") as temp:
        root = Path(temp)
        for entry in program["files"] + program["shared_files"]:
            if program.get("source") == PROJECT_SOURCE:
                data = (CORPUS_PATH.parent / entry["path"]).read_bytes()
            else:
                data = _pinned_source(entry, samples_root)
            destination = root / entry["path"]
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_bytes(data)
        sample = root / program["sample_dir"]
        subprocess.run(["make", target], cwd=sample, env=env, check=True, timeout=180)
        with (sample / target).open("rb") as elf:
            out.parent.mkdir(parents=True, exist_ok=True)
            with out.open("xb") as output:
                shutil.copyfileobj(elf, output)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest="command", required=True)
    build = commands.add_parser("build", help="build one program's PSP ELF with a locked PSPDEV installation")
    build.add_argument("program", help="program ID from the corpus manifest")
    build.add_argument("--pspdev", type=Path, required=True)
    build.add_argument("--out", type=Path, required=True, help="new output ELF file")
    args = parser.parse_args()
    try:
        build_program(args.program, args.pspdev, args.out)
    except (CorpusError, OSError, subprocess.SubprocessError) as error:
        parser.exit(1, f"homebrew corpus: {error}\n")
    print(f"Built {args.program}: {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
