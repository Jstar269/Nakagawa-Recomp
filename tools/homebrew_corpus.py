# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The public PSP homebrew corpus (#2144): load, validate, build and smoke-test it from its pins.

The corpus lists open-source programs. Their sources are not copied into this repository. Most
ship in the PSPDEV release archive that ``assets/upstream/pspdev.lock.json`` pins by SHA-256; a
program that names one of the corpus's ``git_sources`` comes from that repository at one exact
commit instead. Either way each file is named here by its Git blob SHA-1 at the pin, and the
blob ID is recomputed before a build, so other sources than the pin are refused, never used
silently. A program with ``"source": "project"`` is this project's own: its files
stand beside ``corpus.json``, and only the libraries it links come from the PSPDEV.

Build one guest ELF from an installed copy of the locked PSPDEV release:

    python tools/homebrew_corpus.py build gu-cube --pspdev /usr/local/pspdev --out build/cube.elf

``fetch`` is the only command that uses the network. It gets the pinned commits of the Git
sources into a folder, which ``build`` and ``smoke`` then read offline as ``--sources``:

    python tools/homebrew_corpus.py fetch --sources build/homebrew-sources

``smoke`` builds programs, imports each like a user's homebrew, builds its package and plays it
in the native player in a hidden window (Linux, with a Vulkan device and a display such as Xvfb):

    xvfb-run -a python tools/homebrew_corpus.py smoke controller-basic \\
        --pspdev /usr/local/pspdev --work build/homebrew-smoke

It writes ``<work>/<program>/result.json``. A failure names its stage and the boundary the
runtime stopped at. A program the corpus records as ``KNOWN_FAIL`` stays visible as that.
Exit status: 0 when every result is the one the corpus expects, 1 when one is not, 2 when the
host lacks something the smoke needs (``BLOCKED``, never a pass). A window that cannot open, for
example without a working Vulkan driver, shows only once a program is started.
"""

from __future__ import annotations

import argparse
from collections import Counter
from contextlib import suppress
from dataclasses import dataclass, field
import hashlib
import json
import os
import re
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import traceback
from pathlib import Path
from typing import Any, NoReturn, TypeGuard

ROOT = Path(__file__).resolve().parent.parent
CORPUS_PATH = ROOT / "tests" / "fixtures" / "homebrew_corpus" / "corpus.json"
PSPDEV_LOCK_PATH = ROOT / "assets" / "upstream" / "pspdev.lock.json"
FAILURE_CODES_PATH = ROOT / "assets" / "failure_codes.json"

#: Licences GPL-3.0-or-later can take in (AGENTS.md Section 4); the corpus admits only these.
COMPATIBLE_LICENSES = frozenset({"BSD-3-Clause", "BSD-2-Clause", "MIT", "Apache-2.0", "Zlib", "CC0-1.0", "Unlicense"})
MIN_PROGRAMS = 3
#: A program's ``source`` when its files are tracked beside the corpus file.
PROJECT_SOURCE = "project"

_SHA1 = re.compile(r"[0-9a-f]{40}")
_SHA256 = re.compile(r"[0-9a-f]{64}")
_ID = re.compile(r"[a-z0-9]+(-[a-z0-9]+)*")
_TARGET = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]*")
#: One job of this repository's hosted CI, whose log shows the result.
_HOSTED_JOB = re.compile(r"https://github\.com/Jstar269/[Nn]akagawa-[Rr]ecomp/actions/runs/[0-9]+/job/[0-9]+")
_REPOSITORY = re.compile(r"https://[a-z0-9.-]+(/[A-Za-z0-9._-]+)+")
#: The two route steps a smoke needs (docs/DEBUGGING.md, "Naming the buttons a route presses").
_PAD_STEP = re.compile(r"DELAY [1-9][0-9]{0,3}|PRESS [A-Z]+(\+[A-Z]+)* [1-9][0-9]{0,3}")

#: Variables that make Git read or write another repository than the one a command names.
_GIT_REDIRECTS = ("GIT_DIR", "GIT_WORK_TREE", "GIT_COMMON_DIR", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY",
                  "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_NAMESPACE")
_MAKE_VARIABLES = ("MAKEFLAGS", "GNUMAKEFLAGS", "MFLAGS", "MAKEFILES")

#: How long a program runs, in VBlanks of about a sixtieth of a second: four seconds.
SMOKE_VBLANKS = 240
#: A picture counts as drawn when this many pixels differ from its most common colour: more than
#: stray pixels, and less than one line of the debug screen's 8x8 text.
MIN_DRAWN_PIXELS = 200
#: Sound counts as played when this much of the device mix is not silent.
MIN_SOUND_SECONDS = 0.1
#: The runtime's names for a host that cannot show the game window (docs/FAILURE_CODES.md). They
#: say nothing about the program, so a run that stops there is BLOCKED.
HOST_BOUNDARIES = frozenset({"window-unavailable", "display-unsupported"})
#: What a failure is called when nothing named its cause. Any fault can end that way, so a
#: KNOWN_FAIL cannot be recorded with one of these or it would hide the next, different fault.
UNNAMED_BOUNDARIES = frozenset({"RUN_FAILED", "UNNAMED_FAILURE", "TIMED_OUT", "PROCESS_LEFT_RUNNING", "SMOKE_ERROR"})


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


def _check_file_entry(program_id: str, entry: dict[str, Any], seen: set[str], upstream_root: str, *,
                      project: bool = False) -> None:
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
    if not _is_contained_relative(upstream) or not upstream.startswith(upstream_root):
        _fail(f"{program_id}: {path} must name its upstream path under {upstream_root or 'the repository'}")


def _check_git_source(source_id: str, source: dict[str, Any]) -> None:
    if not _ID.fullmatch(source_id):
        _fail(f"git source id {source_id!r} is malformed")
    if source.get("license_expression") not in COMPATIBLE_LICENSES:
        _fail(f"{source_id}: licence {source.get('license_expression')!r} is not GPL-3.0-or-later compatible")
    if not isinstance(source.get("repository"), str) or not _REPOSITORY.fullmatch(source["repository"]):
        _fail(f"{source_id}: repository must be a plain https:// URL")
    for key in ("commit", "license_blob_sha1"):
        if not _SHA1.fullmatch(str(source.get(key, ""))):
            _fail(f"{source_id}: {key} must be a full 40-hex Git ID, never a branch or tag")
    if not _is_contained_relative(source.get("license_file")) or not source.get("project"):
        _fail(f"{source_id}: project and license_file are required")


def _check_evidence(program_id: str, evidence: object, checks: list[str]) -> None:
    """A PASS rests on a hosted run of a gate that still re-runs it; a local run never makes one."""
    keys = {"commit", "environment", "gate", "checks", "run"}
    if not isinstance(evidence, dict) or set(evidence) != keys:
        _fail(f"{program_id}: PASS needs expected.evidence with exactly {', '.join(sorted(keys))}")
    if not _SHA1.fullmatch(str(evidence["commit"])):
        _fail(f"{program_id}: evidence.commit must be the full 40-hex Nakagawa commit that ran")
    if not isinstance(evidence["environment"], str) or not evidence["environment"].startswith("GitHub-hosted "):
        _fail(f"{program_id}: evidence.environment must name the GitHub-hosted runner it ran on")
    if not isinstance(evidence["gate"], str) or not evidence["gate"].strip():
        _fail(f"{program_id}: evidence.gate must name the hosted CI step that re-runs the check")
    if not isinstance(evidence["run"], str) or not _HOSTED_JOB.fullmatch(evidence["run"]):
        _fail(f"{program_id}: evidence.run must link the hosted job")
    measured = evidence["checks"]
    if not isinstance(measured, list) or sorted(map(str, measured)) != sorted(checks):
        _fail(f"{program_id}: evidence.checks must be the program's smoke checks, {', '.join(checks)}")


def _check_smoke(program_id: str, smoke: object, checks: list[str]) -> None:
    """The program's own run settings: how long it runs, what it is given and what it saves."""
    if not isinstance(smoke, dict) or not set(smoke) <= {"vblanks", "pad", "save_file"}:
        _fail(f"{program_id}: smoke takes only vblanks, pad and save_file")
    vblanks = smoke.get("vblanks", SMOKE_VBLANKS)
    if type(vblanks) is not int or not 60 <= vblanks <= 3600:
        _fail(f"{program_id}: smoke.vblanks must be a whole number from 60 to 3600")
    pad = smoke.get("pad", [])
    if not isinstance(pad, list) or not all(isinstance(step, str) and _PAD_STEP.fullmatch(step) for step in pad):
        _fail(f"{program_id}: smoke.pad takes only 'DELAY <samples>' and 'PRESS <buttons> <samples>' steps")
    presses = sum(step.startswith("PRESS ") for step in pad)
    if "scripted_input" in checks and not presses:
        _fail(f"{program_id}: scripted_input needs a PRESS step in smoke.pad")
    if "save_round_trip" in checks:
        if not _is_contained_relative(smoke.get("save_file")):
            _fail(f"{program_id}: save_round_trip needs smoke.save_file, a path below PSP/SAVEDATA")
        if presses < 2:
            _fail(f"{program_id}: save_round_trip needs a press that saves and a later one that loads")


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

    git_sources = corpus.get("git_sources", {})
    for source_id, git_source in git_sources.items():
        _check_git_source(source_id, git_source)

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
        if "source" in program and not project and program["source"] not in git_sources:
            _fail(f"{program_id}: source must be {PROJECT_SOURCE!r} or a pinned Git source: {program['source']!r} is "
                  "not one of the corpus's git_sources")
        upstream_root = "" if "source" in program else "src/samples/"
        seen: set[str] = set()
        for entry in program.get("files", []) + program.get("shared_files", []):
            _check_file_entry(program_id, entry, seen, upstream_root, project=project)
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
        if type(program.get("prx", False)) is not bool:
            _fail(f"{program_id}: prx must be true or false")
        checks = program.get("smoke_checks", [])
        if "first_frame" not in checks or not set(checks) <= vocabulary:
            _fail(f"{program_id}: smoke_checks must include first_frame and use only the vocabulary")
        _check_smoke(program_id, program.get("smoke", {}), checks)
        expected = program.get("expected", {})
        status = expected.get("status")
        if status not in statuses:
            _fail(f"{program_id}: expected.status {status!r} is not one of {sorted(statuses)}")
        if status == "PASS":
            _check_evidence(program_id, expected.get("evidence"), checks)
        elif "evidence" in expected:
            _fail(f"{program_id}: expected.evidence is refused on {status}: only a measured PASS can carry evidence")
        issue = expected.get("issue")
        if status == "KNOWN_FAIL" and not (type(issue) is int and issue > 0):
            _fail(f"{program_id}: KNOWN_FAIL needs the number of the issue that tracks it")
        boundary = expected.get("boundary")
        if boundary is not None and status != "KNOWN_FAIL":
            _fail(f"{program_id}: expected.boundary names where a KNOWN_FAIL stops, and only that")
        if status == "KNOWN_FAIL" and (not isinstance(boundary, str) or not boundary
                                       or boundary in HOST_BOUNDARIES | UNNAMED_BOUNDARIES):
            _fail(f"{program_id}: KNOWN_FAIL needs expected.boundary, the name of where the program stops")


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


def _clean_env(*names: str) -> dict[str, str]:
    return {key: value for key, value in os.environ.items() if key not in names}


def _git(*args: str | Path, timeout: int = 60) -> bytes:
    """Run Git on the repository the arguments name and no other; its error is the CorpusError."""
    result = subprocess.run(["git", *map(str, args)], env=_clean_env(*_GIT_REDIRECTS) | {"GIT_TERMINAL_PROMPT": "0"},
                            stdin=subprocess.DEVNULL, capture_output=True, timeout=timeout)
    if result.returncode:
        detail = result.stderr.decode("utf-8", errors="replace").strip().splitlines()
        _fail(f"git {args[0] if args[0] != '-C' else args[2]} failed: {detail[-1] if detail else result.returncode}")
    return result.stdout


def _source_repository(source_id: str, source: dict[str, Any], sources: Path) -> Path:
    return sources.resolve() / f"{source_id}-{source['commit'][:12]}.git"


def fetch_source(source_id: str, source: dict[str, Any], sources: Path) -> Path:
    """Fetch one Git source's pinned commit, and nothing newer, into a bare repository."""
    repository = _source_repository(source_id, source, sources)
    if not repository.exists():
        repository.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".fetch-", dir=repository.parent) as temp:
            bare = Path(temp) / "source.git"
            _git("init", "--quiet", "--bare", bare)
            _git("-C", bare, "fetch", "--quiet", "--no-tags", "--depth=1", source["repository"], source["commit"],
                 timeout=600)
            verify_git_source(source_id, source, bare)
            bare.rename(repository)
    verify_git_source(source_id, source, repository)
    return repository


def verify_git_source(source_id: str, source: dict[str, Any], repository: Path) -> None:
    """Refuse a repository that lacks the pinned commit or holds another licence text at it."""
    if not (repository / "HEAD").is_file():
        _fail(f"{source_id}: {source['repository']} at {source['commit']} is not fetched; run the fetch command")
    licence = {"upstream_path": source["license_file"], "git_blob_sha1": source["license_blob_sha1"]}
    try:
        _pinned_blob(licence, source["commit"], repository)
    except CorpusError as error:
        raise CorpusError(f"{source_id}: not the pinned licence text: {error}") from error


def _pinned_blob(entry: dict[str, Any], commit: str, repository: Path) -> bytes:
    """A pinned file's bytes from the commit itself, so no checkout filter or link can change them.

    The bytes are hashed too: Git prints a replaced object (``git replace``) or an overwritten one
    under the ID it was asked for.
    """
    path = entry["upstream_path"]
    actual = _git("-C", repository, "rev-parse", "--verify", f"{commit}:{path}").decode("ascii").strip()
    if actual != entry["git_blob_sha1"]:
        _fail(f"{path}: blob {actual}, pinned {entry['git_blob_sha1']}")
    data = _git("-C", repository, "cat-file", "blob", actual)
    if (read := git_blob_sha1(data)) != actual:
        _fail(f"{path}: the repository holds other bytes (blob {read}) under the pinned ID {actual}")
    return data


def verify_sources(corpus: dict[str, Any], samples_root: Path) -> list[str]:
    """Recompute the Git blob ID of every file pinned to the PSPDEV archive; return the differences."""
    root = samples_root.resolve()
    differences: list[str] = []
    for program in corpus["programs"]:
        if "source" in program:
            continue
        for entry in program["files"] + program["shared_files"]:
            try:
                _pinned_source(entry, root)
            except CorpusError as error:
                differences.append(str(error))
    return differences


def _program(corpus: dict[str, Any], program_id: str) -> dict[str, Any]:
    program: dict[str, Any] | None = next((item for item in corpus["programs"] if item["id"] == program_id), None)
    if program is None:
        _fail(f"unknown corpus program: {program_id}")
    return program


def _find_make(path: str | None = None) -> str | None:
    """GNU Make on *path* (PATH without one), or None: an MSYS2 UCRT64 setup has only mingw32-make (#6032)."""
    return shutil.which("mingw32-make", path=path) or shutil.which("make", path=path)


def _make_program(path: str) -> str:
    """GNU Make on *path*, asked for as the other tools do."""
    make = _find_make(path)
    if make is None:
        _fail("GNU Make is missing: PATH has neither mingw32-make nor make")
    return make


def build_program(program_id: str, pspdev: Path, out: Path, sources: Path | None = None) -> None:
    """Build a pinned program's guest ELF or PRX in scratch and write it to a new output file."""
    corpus = load_corpus()
    validate(corpus)
    program = _program(corpus, program_id)

    pspdev = pspdev.resolve()
    samples_root = (pspdev / corpus["source"]["delivery"]["samples_root"]).resolve()
    env = _clean_env(*_MAKE_VARIABLES)
    env.update(PSPDEV=str(pspdev), PATH=str(pspdev / "bin") + os.pathsep + os.environ.get("PATH", ""))
    # A PRX build's .elf still needs relocating; the .prx made from it is what its package holds.
    target = program["target"] + (".prx" if program.get("prx") else ".elf")
    for tool in ("psp-gcc", "psp-config"):
        if not (pspdev / "bin" / tool).is_file():
            _fail(f"PSPDEV installation is missing bin/{tool}")
    source, repository = None, None
    if program.get("source", PROJECT_SOURCE) != PROJECT_SOURCE:
        source = corpus["git_sources"][program["source"]]
        if sources is None:
            _fail(f"{program_id}: built from {source['repository']}; pass --sources, the folder fetch wrote")
        repository = _source_repository(program["source"], source, sources)
        verify_git_source(program["source"], source, repository)
    with tempfile.TemporaryDirectory(prefix="nk-homebrew-") as temp:
        root = Path(temp)
        for entry in program["files"] + program["shared_files"]:
            if program.get("source") == PROJECT_SOURCE:
                data = (CORPUS_PATH.parent / entry["path"]).read_bytes()
            elif source is not None and repository is not None:
                data = _pinned_blob(entry, source["commit"], repository)
            else:
                data = _pinned_source(entry, samples_root)
            destination = root / entry["path"]
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_bytes(data)
        sample = root / program["sample_dir"]
        subprocess.run([_make_program(env["PATH"]), target], cwd=sample, env=env, check=True, timeout=180)
        with (sample / target).open("rb") as elf:
            out.parent.mkdir(parents=True, exist_ok=True)
            with out.open("xb") as output:
                shutil.copyfileobj(elf, output)


def linux_pidfds_available() -> bool:
    if not hasattr(os, "pidfd_open") or not hasattr(signal, "pidfd_send_signal"):
        return False
    try:
        fd = os.pidfd_open(os.getpid())
        try:
            signal.pidfd_send_signal(fd, 0)
        finally:
            os.close(fd)
    except OSError:
        return False
    return True


def stop_phase_session(process: subprocess.Popen[bytes]) -> bool:
    """Stop live members of this phase's Linux session and report if any were stopped."""
    # Keep the original leader unreaped until cleanup completes. Even if it has
    # exited, its PID still identifies this session and cannot have been recycled.
    session = process.pid
    if process.returncode is not None or os.getsid(session) != session:
        raise RuntimeError("cannot verify ownership of the phase's session")

    deadline = time.monotonic() + 5.0
    empty_scan = False
    stopped = False
    while time.monotonic() < deadline:
        live = False
        for entry in Path("/proc").iterdir():
            if not entry.name.isdigit():
                continue
            pid = int(entry.name)
            with suppress(ProcessLookupError):
                if os.getsid(pid) != session:
                    continue
                fd = os.pidfd_open(pid)
                try:
                    # The PID could have changed owners before pidfd_open. Check
                    # membership again and signal the open identity, not its number.
                    if os.getsid(pid) != session:
                        continue
                    watcher = select.poll()
                    watcher.register(fd, select.POLLIN)
                    if not watcher.poll(0):
                        live = True
                        signal.pidfd_send_signal(fd, signal.SIGKILL)
                        stopped = True
                finally:
                    os.close(fd)
        # Rescan for a child created while the first scan was still in progress.
        if not live and empty_scan:
            return stopped
        empty_scan = not live
        time.sleep(0.01)
    raise TimeoutError("some processes in the phase's session are still alive")


@dataclass(frozen=True)
class SessionResult:
    output: str
    returncode: int
    timed_out: bool
    leaked: bool


def run_session(argv: list[str | Path], env: dict[str, str], *, timeout: int) -> SessionResult:
    """Run one command in a session of its own and stop everything it started before returning."""
    # Waiting on the pidfd observes exit without reaping the session leader.
    # communicate() may reap it while handling Ctrl-C, losing our identity anchor.
    with tempfile.TemporaryFile() as log:
        process = subprocess.Popen(argv, cwd=ROOT, env=env, stdin=subprocess.DEVNULL, stdout=log,
                                   stderr=subprocess.STDOUT, start_new_session=True)
        try:
            fd = os.pidfd_open(process.pid)
            try:
                watcher = select.poll()
                watcher.register(fd, select.POLLIN)
                exited = bool(watcher.poll(timeout * 1000))
            finally:
                os.close(fd)
        finally:
            try:
                stopped = stop_phase_session(process)
            except KeyboardInterrupt:
                stop_phase_session(process)
                process.wait(timeout=10)
                raise
            process.wait(timeout=10)
        log.seek(0)
        output = log.read().decode("utf-8", errors="replace")
    return SessionResult(output, process.returncode, not exited, stopped)


class SmokeFailure(CorpusError):
    """A smoke stage or check that failed, with the boundary that stopped it."""

    def __init__(self, stage: str, boundary: str, detail: str) -> None:
        super().__init__(f"{stage}: {boundary}: {detail}")
        self.stage, self.boundary, self.detail = stage, boundary, detail


@dataclass
class RunEvidence:
    """What one play left behind: the runtime's log, the presented pictures and the save."""

    log: str
    #: The presented 480x272 RGB pictures by the VBlank that showed them.
    frames: dict[int, bytes] = field(default_factory=dict)
    save_files: list[Path] = field(default_factory=list)


def _pixels(rgb: bytes) -> zip[tuple[int, int, int]]:
    return zip(rgb[::3], rgb[1::3], rgb[2::3], strict=True)


def _background_and_drawn(rgb: bytes) -> tuple[tuple[int, int, int], int]:
    """The picture's most common colour and how many pixels differ from it."""
    pixels = Counter(_pixels(rgb))
    background, count = pixels.most_common(1)[0]
    return background, pixels.total() - count


def drawn_pixels(rgb: bytes) -> int:
    """How many pixels differ from the picture's most common colour."""
    return _background_and_drawn(rgb)[1]


def _has_extra_pixels(rgb: bytes, complete: bytes, background: tuple[int, int, int]) -> bool:
    """Whether ``rgb`` has a non-background pixel that differs from ``complete``."""
    return rgb != complete and any(
        pixel != ref and pixel != background for pixel, ref in zip(_pixels(rgb), _pixels(complete), strict=True)
    )


def pad_reads(log: str) -> list[tuple[int, int]]:
    """Each scripted pad state the guest read, as (VBlank, button mask), in order."""
    return [(int(vblank), int(mask, 16)) for vblank, mask in
            re.findall(r"^ctrl_read: vcount=(\d+) guest read scripted (0x[0-9a-f]+) ", log, re.M)]


def _pictures(evidence: RunEvidence, first: int, last: int) -> list[bytes]:
    """The pictures presented after VBlank ``first`` up to and including VBlank ``last``."""
    return [rgb for vblank, rgb in sorted(evidence.frames.items()) if first < vblank <= last]


def check_nonblank_frame(evidence: RunEvidence) -> str:
    best = max((drawn_pixels(rgb) for rgb in evidence.frames.values()), default=0)
    if best < MIN_DRAWN_PIXELS:
        raise SmokeFailure("nonblank_frame", "BLANK_PICTURE",
                           f"no picture of {len(evidence.frames)} has {MIN_DRAWN_PIXELS} drawn pixels (most: {best})")
    return f"{best} drawn pixels"


def check_scripted_input(evidence: RunEvidence) -> str:
    """The first press must change a picture that stood still before it.

    A program that redraws its one framebuffer in place can be caught half drawn, lacking only
    drawn pixels of its finished picture. So the fullest picture before the press must appear at
    least twice, no other picture before it may have pixels the fullest lacks, and a picture while
    the button is held counts as changed only if it has a non-background pixel the fullest lacks.
    """
    reads = pad_reads(evidence.log)
    press = next((index for index, (_, mask) in enumerate(reads) if mask), None)
    if press is None:
        raise SmokeFailure("scripted_input", "PRESS_NOT_READ", "the program never read the scripted press")
    start = reads[press][0]
    end = reads[press + 1][0] if press + 1 < len(reads) else sys.maxsize
    # A picture shown in the VBlank of the read was drawn before the program could react to it.
    before, held = _pictures(evidence, 0, start), _pictures(evidence, start, end)
    counts = Counter(before)
    if len(before) < 4:
        most_same = max(counts.values(), default=0)
        raise SmokeFailure("scripted_input", "PICTURE_NOT_STILL",
                           f"only {len(before)} pictures before the press ({most_same} the same), "
                           "so a change would prove nothing")
    drawn = {rgb: _background_and_drawn(rgb) for rgb in counts}
    complete = max(counts, key=lambda rgb: (drawn[rgb][1], counts[rgb]))
    background, _ = drawn[complete]
    same = counts[complete]
    extra = sum(count for rgb, count in counts.items() if _has_extra_pixels(rgb, complete, background))
    if same < 2 or extra:
        raise SmokeFailure("scripted_input", "PICTURE_NOT_STILL",
                           f"the picture did not stand still before the press ({same} of {len(before)} matched the "
                           f"fullest, {extra} had pixels it lacked), so a change would prove nothing")
    extra_in_held = {rgb: _has_extra_pixels(rgb, complete, background) for rgb in set(held) - counts.keys()}
    changed = sum(extra_in_held.get(rgb, False) for rgb in held)
    if 2 * changed <= len(held):
        raise SmokeFailure("scripted_input", "PICTURE_UNCHANGED",
                           f"the press was read, but only {changed} of {len(held)} pictures while it was held are new")
    return f"{changed} of {len(held)} pictures changed while the button was held"


def check_audio_output(evidence: RunEvidence) -> str:
    stats = re.search(r"^AUDIODUMP: .* rate=(\d+) channels=\d+ frames=(\d+) .*silent_frames=(\d+) .*peak=(\d+) ",
                      evidence.log, re.M)
    if stats is None:
        raise SmokeFailure("audio_output", "NO_AUDIO_MIX", "the run closed no device mix")
    rate, frames, silent, peak = map(int, stats.groups())
    seconds = (frames - silent) / rate if rate else 0.0
    if seconds < MIN_SOUND_SECONDS or not peak:
        raise SmokeFailure("audio_output", "SILENT", f"{seconds:.2f} s of the mix has sound (peak {peak})")
    return f"{seconds:.2f} s of sound, peak {peak}"


def check_save_round_trip(evidence: RunEvidence) -> str:
    """The program's save utility wrote a file, and a later load read that file back.

    The runtime's log gives the size of a save, and the size and first four bytes of a load, so
    that much is compared with the stored file. A difference after the fourth byte is not seen.
    """
    done: dict[str, tuple[int, str]] = {}
    pending: tuple[str, int, str] | None = None
    for line in evidence.log.splitlines():
        if moved := re.fullmatch(r"savedata: (SAVE|LOAD) .* \((\d+) bytes\)(?: -> .* first=([0-9a-f]{8}))?", line):
            pending = (moved[1], int(moved[2]), moved[3] or "")
        elif finished := re.match(r"SavedataUpdate: FINISHED result=(0x[0-9a-f]{8}) ", line):
            if int(finished[1], 16):
                raise SmokeFailure("save_round_trip", finished[1], "the save utility ended with this result")
            # A load counts only after a save, or it read something this run did not write.
            if pending and (pending[0] == "SAVE" or "SAVE" in done):
                done[pending[0]] = pending[1:]
            pending = None
    if set(done) != {"SAVE", "LOAD"}:
        raise SmokeFailure("save_round_trip", "NOT_READ_BACK" if done else "NOT_SAVED",
                           "the run did not finish a save and then a load")
    if len(evidence.save_files) != 1:
        raise SmokeFailure("save_round_trip", "SAVE_FILE_MISSING",
                           f"{len(evidence.save_files)} files of the expected name are on the Memory Stick")
    data = evidence.save_files[0].read_bytes()
    if not data.strip(b"\0") or done["LOAD"] != (len(data), data[:4].hex()) or done["SAVE"][0] != len(data):
        raise SmokeFailure("save_round_trip", "SAVE_DIFFERS",
                           "the save, the stored file and the load differ in size or first bytes, or all are zero")
    return f"{len(data)} bytes saved and stored; the load has the same size and first {min(4, len(data))} bytes"


#: The checks that read what a play left behind. first_frame is the launch's own acceptance.
EVIDENCE_CHECKS = {
    "nonblank_frame": check_nonblank_frame,
    "scripted_input": check_scripted_input,
    "audio_output": check_audio_output,
    "save_round_trip": check_save_round_trip,
}


def runtime_boundary(log: str) -> str | None:
    """The name the runtime's own output gives to what stopped it, or None."""
    import nk_cli  # Imported here: only a smoke that failed needs the bring-up's classifier.

    imports = nk_cli._runtime_import_rows(log, [])
    if imports:
        return str(imports[-1]["nid_name"] or imports[-1]["nid"])
    stop = nk_cli.runtime_stop(log)
    if stop is not None and stop[0] == "IMPORT":
        return str(stop[1])
    # The stop event names what ended the run. A SEMANTIC_BOUNDARY line can also report a limit
    # that the runtime ran on from.
    events = re.findall(r"^BOOT_EVENT phase=stop reason=semantic-boundary boundary=([a-z0-9-]+)(?: issue=\d+)?$",
                        log, re.M)
    if events:
        return str(events[-1])
    if stop is not None:
        return str(stop[1])
    kind = nk_cli.runtime_output_kind(log, [])
    return None if kind in ("EMPTY", "OTHER") else kind


def named_code(output: str) -> str | None:
    """The last failure code of docs/FAILURE_CODES.md that a tool's output names, or None."""
    codes: dict[str, Any] = json.loads(FAILURE_CODES_PATH.read_text(encoding="utf-8"))["codes"]
    words: list[str] = re.findall(r"[A-Z][A-Z0-9_]{3,}", output)
    return next((word for word in reversed(words) if word in codes), None)


@dataclass(frozen=True)
class SmokeHost:
    """The tools and folders every program of one smoke shares."""

    pspdev: Path
    work: Path
    sources: Path | None
    python: str

    @property
    def tools(self) -> Path:
        return self.work / "tools"

    def env(self) -> dict[str, str]:
        # Limit the route to its own profiles, build and caches. Ignore inherited runtime
        # debug knobs that could alter rendering or direct a child to another profile.
        env = {key: value for key, value in _clean_env(*_MAKE_VARIABLES).items()
               if not key.startswith(("NK_", "NAKAGAWA_", "SR_")) or key == "SR_SOURCE_COMMIT"}
        temp = self.work / "tmp"
        temp.mkdir(parents=True, exist_ok=True)
        env.update(PYTHON=self.python, TMPDIR=str(temp), NK_BUILD_ROOT=str(self.work / "runtime-build"),
                   SDL_AUDIODRIVER="dummy")
        for name in ("config", "data", "cache", "state"):
            env[f"XDG_{name.upper()}_HOME"] = str(self.work / "host" / name)
        return env


def host_problems(pspdev: Path) -> list[str]:
    """What this host lacks for a smoke; an empty list when it can run one."""
    if not sys.platform.startswith("linux") or not linux_pidfds_available():
        return ["Linux with pidfds (the corpus builds with the Linux PSPDEV release)"]
    problems = [] if _find_make() else ["mingw32-make or make on PATH"]
    if shutil.which("gcc") is None:
        problems.append("gcc on PATH")
    problems += [f"bin/{tool} in the PSPDEV installation" for tool in ("psp-gcc", "psp-config", "mksfoex", "pack-pbp")
                 if not (pspdev / "bin" / tool).is_file()]
    if not (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")):
        problems.append("a display (Xvfb is enough)")
    if os.environ.get("SDL_VIDEODRIVER") in ("dummy", "offscreen"):
        problems.append("an SDL video driver with a window")
    if shutil.which(os.environ.get("PYTHON") or sys.executable) is None:
        problems.append("the Python that PYTHON names")
    return problems


def _run_stage(stage: str, argv: list[str | Path], env: dict[str, str], *, log: Path, timeout: int = 120,
               exit_code: int = 0) -> str:
    result = run_session(argv, env, timeout=timeout)
    log.parent.mkdir(parents=True, exist_ok=True)
    log.write_text(result.output, encoding="utf-8")
    if result.timed_out:
        raise SmokeFailure(stage, "TIMED_OUT", f"no result after {timeout} s ({log.name})")
    if result.leaked:
        raise SmokeFailure(stage, "PROCESS_LEFT_RUNNING", f"it ended while a process it started ran on ({log.name})")
    if result.returncode != exit_code:
        raise SmokeFailure(stage, named_code(result.output) or "UNNAMED_FAILURE",
                           f"exit status {result.returncode} ({log.name})")
    return result.output


def _play(host: SmokeHost, program: dict[str, Any], folder: Path) -> RunEvidence:
    """Take one program from its pins to a finished run in the native player."""
    env = host.env()
    stage_env = env | {"SDL_VIDEODRIVER": "dummy"}
    logs, title = folder / "logs", program["title"]
    elf, sfo = folder / "program.elf", folder / "PARAM.SFO"
    eboot = folder / "package" / program["target"].upper() / "EBOOT.PBP"
    eboot.parent.mkdir(parents=True)
    argv: list[str | Path] = [host.python, Path(__file__), "build", program["id"], "--pspdev", host.pspdev, "--out", elf]
    if host.sources is not None:
        argv += ["--sources", host.sources]
    _run_stage("build", argv, env, log=logs / "build.txt", timeout=240)
    pack = host.pspdev / "bin" / "pack-pbp"
    _run_stage("package", [host.pspdev / "bin" / "mksfoex", title, sfo], env, log=logs / "sfo.txt")
    _run_stage("package", [pack, eboot, sfo, *["NULL"] * 5, elf, "NULL"], env, log=logs / "pbp.txt")

    user, player = folder / "user", host.tools / "nakagawa_player"
    # Frame pacing off: with it on, the runtime drops a present that misses its host-time slot,
    # and the picture capture armed for it, so a slow host loses evidence (#5526).
    (user / "config").mkdir(parents=True)
    (user / "config" / "settings.json").write_text(json.dumps({"schema_version": 2, "fps_cap": 0}), encoding="utf-8")
    # The import of a title nobody has checked ends at the title list, with status 3.
    imported = _run_stage("import", [player, f"--user-data-root={user}", f"--iso={eboot}", "--stage-only"],
                          stage_env, log=logs / "import.txt", exit_code=3)
    found = re.search(rf"Disc ID: (X[A-Z]{{3}}\d{{5}}), Title: {re.escape(title)}, Supported: 0", imported)
    if found is None:
        raise SmokeFailure("import", named_code(imported) or "NOT_IMPORTED", "the player listed no such title")
    disc_id = found[1]
    manifest = json.loads((user / "experimental" / disc_id / "profile.json").read_text(encoding="utf-8"))["manifest"]
    iso, = (user / "discs" / disc_id).glob("*.iso")
    # The record ADD TO LIBRARY writes; the package builder and the player then read it as theirs.
    (user / "library.json").write_text(json.dumps({"schema_version": 1, "games": [{
        "disc_id": disc_id, "title_id": manifest["id"], "title_name": title, "is_experimental": True,
        "selected_executable": "EBOOT.BIN", "iso_path": str(iso)}]}), encoding="utf-8")
    built = _run_stage("compile", [host.tools / "test_package_builder", "--build-package", ROOT, user, disc_id,
                                   user / "logs"], stage_env, log=logs / "compile.txt", timeout=960)
    if "PACKAGE_BUILD_ROUTE status=PASS" not in built:
        raise SmokeFailure("compile", named_code(built) or "NOT_BUILT", "the package builder reported no package")
    valid = _run_stage("compile", [host.tools / "test_player_state", "--validate-package", user, disc_id,
                                   manifest["id"], "1", "EBOOT.BIN"], stage_env, log=logs / "validate.txt")
    if "PACKAGE_STATUS=OK" not in valid:
        raise SmokeFailure("compile", named_code(valid) or "PACKAGE_REFUSED", "the player refuses the package")

    smoke = program.get("smoke", {})
    vblanks = smoke.get("vblanks", SMOKE_VBLANKS)
    run_env = env | {"SR_WINDOW_HIDDEN": "1", "SR_EXIT_AT_VBLANK": str(vblanks), "SR_INLOG": "1", "SR_DLGLOG": "1",
                     "SR_FBSNAP": "2", "SR_FBSNAP_WINDOWS": f"0-{vblanks}",
                     "SR_AUDIODUMP": str(folder / "mix.wav")}
    if smoke.get("pad"):
        pad = folder / "pad.txt"
        # The last step makes the program read the release of the last press too.
        pad.write_text("\n".join([*smoke["pad"], "DELAY 1", "END", ""]), encoding="utf-8")
        run_env["SR_PADSCRIPT"] = str(pad)
    else:
        run_env["SR_NOINPUT"] = "1"
    launch = run_session([player, "--empty", "--launch-index=0", f"--runtime-root={user}",
                          f"--user-data-root={user}"], run_env, timeout=30 + vblanks // 10)
    (logs / "launch.txt").write_text(launch.output, encoding="utf-8")
    runtime_log = user / "logs" / f"game-{disc_id}-last.txt"
    log = runtime_log.read_text(encoding="utf-8", errors="replace") if runtime_log.is_file() else ""
    seen = f"launch.txt, {runtime_log.name}"
    if launch.timed_out or launch.leaked or launch.returncode or not log:
        raise SmokeFailure("first_frame", runtime_boundary(log) or named_code(launch.output) or "RUN_FAILED",
                           f"the run {'hung' if launch.timed_out else f'ended with status {launch.returncode}'} ({seen})")
    if "BOOT_EVENT phase=first_frame " not in log:
        raise SmokeFailure("first_frame", runtime_boundary(log) or "NO_FRAME", f"no frame was presented ({seen})")
    # On a loaded host the runtime can see its limit a VBlank or more late, and says how late.
    end = re.search(rf"^BOOT_EVENT phase=exit_at_vblank vblanks=(\d+) \(SR_EXIT_AT_VBLANK={vblanks}\)$", log, re.M)
    if end is None or int(end[1]) < vblanks:
        raise SmokeFailure("first_frame", runtime_boundary(log) or "ENDED_EARLY",
                           f"the program ended before VBlank {vblanks} ({seen})")
    if smoke.get("pad") and "ROUTE_OK: " not in log:
        raise SmokeFailure("scripted_input", "ROUTE_INCOMPLETE", f"the run ended before the pad steps did ({seen})")
    from make_showcase_animation import read_ppm

    frames = {int(path.stem.removeprefix("frame_v")): read_ppm(path)
              for path in (user / "packages" / disc_id).glob("frame_v*.ppm")}
    save_file = smoke.get("save_file")
    saves = list(user.glob(f"**/PSP/SAVEDATA/{save_file}")) if save_file else []
    return RunEvidence(log, frames, saves)


def smoke_result(program: dict[str, Any], failure: SmokeFailure | None, checks: dict[str, str]) -> dict[str, Any]:
    """Compare what a smoke found with what the corpus expects of the program."""
    expected = program["expected"]
    known = expected["status"] == "KNOWN_FAIL"
    result: dict[str, Any] = {"program": program["id"], "checks": checks, "issue": expected.get("issue")}
    if failure is None:
        # A known failure that passes is news: the corpus then says less than what is true.
        return result | {"status": "UNEXPECTED_PASS" if known else "PASS", "as_expected": not known}
    # A known failure that stops somewhere else is another failure, not the known one.
    same = known and expected.get("boundary") == failure.boundary
    status = "BLOCKED" if failure.boundary in HOST_BOUNDARIES else "KNOWN_FAIL" if same else "FAIL"
    return result | {"status": status, "as_expected": status == "KNOWN_FAIL", "stage": failure.stage,
                     "boundary": failure.boundary, "detail": failure.detail}


def smoke_program(host: SmokeHost, program: dict[str, Any]) -> dict[str, Any]:
    folder = host.work / program["id"]
    folder.mkdir()
    checks: dict[str, str] = {}
    failure = None
    try:
        evidence = _play(host, program, folder)
        checks["first_frame"] = f"ran {program.get('smoke', {}).get('vblanks', SMOKE_VBLANKS)} VBlanks"
        for name in program["smoke_checks"]:
            if name != "first_frame":
                checks[name] = EVIDENCE_CHECKS[name](evidence)
    except SmokeFailure as error:
        failure = error
    except Exception as error:
        # A fault of the smoke itself fails this program by name, and the later ones still run.
        (folder / "error.txt").write_text(traceback.format_exc(), encoding="utf-8")
        failure = SmokeFailure("smoke", "SMOKE_ERROR", f"{type(error).__name__}: {error} (error.txt)")
    result = smoke_result(program, failure, checks)
    (folder / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    return result


def smoke(program_ids: list[str], pspdev: Path, work: Path, sources: Path | None) -> int:
    corpus = load_corpus()
    validate(corpus)
    programs = [_program(corpus, item) for item in program_ids] or corpus["programs"]
    pspdev, work = pspdev.resolve(), work.resolve()
    for program in programs:
        if (work / program["id"]).exists():
            _fail(f"{program['id']}: --work already holds a result for it; remove that folder or name another")
        if program.get("source", PROJECT_SOURCE) != PROJECT_SOURCE and sources is None:
            _fail(f"{program['id']}: needs --sources, the folder the fetch command wrote")
    if problems := host_problems(pspdev):
        print("HOMEBREW_SMOKE status=BLOCKED needs=" + "; ".join(problems))
        return 2
    python = shutil.which(os.environ.get("PYTHON") or sys.executable)
    assert python is not None
    host = SmokeHost(pspdev, work, sources.resolve() if sources else None, python)
    env = host.env() | {"SDL_VIDEODRIVER": "dummy"}
    _run_stage("tools", [_make_program(env.get("PATH", "")), f"-j{os.cpu_count() or 1}", "CC=gcc", f"BUILD_ROOT={host.tools}",
                         "player", "package-builder-test-bin", "player-state-test-bin"], env,
               log=work / "tools.txt", timeout=900)
    unexpected: set[str] = set()
    for program in programs:
        result = smoke_program(host, program)
        if not result["as_expected"]:
            unexpected.add(result["status"])
        line = f"HOMEBREW_SMOKE program={result['program']} status={result['status']}"
        if "boundary" in result:
            line += f" stage={result['stage']} boundary={result['boundary']} issue={result['issue']}: {result['detail']}"
        print(line, flush=True)
        for name, found in result["checks"].items():
            print(f"  {name}: {found}", flush=True)
    if unexpected == {"BLOCKED"}:
        return 2
    return 1 if unexpected else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest="command", required=True)
    build = commands.add_parser("build", help="build one program's PSP ELF or PRX from a locked PSPDEV installation")
    build.add_argument("program", help="program ID from the corpus manifest")
    build.add_argument("--pspdev", type=Path, required=True)
    build.add_argument("--out", type=Path, required=True, help="new output file")
    build.add_argument("--sources", type=Path, help="folder the fetch command wrote")
    fetch = commands.add_parser("fetch", help="fetch the pinned commits of the corpus's Git sources (uses the network)")
    fetch.add_argument("--sources", type=Path, required=True, help="folder to keep them in")
    play = commands.add_parser("smoke", help="build, import, compile and play programs in the native player")
    play.add_argument("programs", nargs="*", metavar="program", help="program IDs (default: the whole corpus)")
    play.add_argument("--pspdev", type=Path, required=True)
    play.add_argument("--work", type=Path, required=True, help="folder for the builds, logs and results")
    play.add_argument("--sources", type=Path, help="folder the fetch command wrote")
    args = parser.parse_args()
    try:
        if args.command == "smoke":
            return smoke(args.programs, args.pspdev, args.work, args.sources)
        if args.command == "fetch":
            corpus = load_corpus()
            validate(corpus)
            for source_id, source in corpus.get("git_sources", {}).items():
                print(f"Fetched {source_id} at {source['commit']}: {fetch_source(source_id, source, args.sources)}")
            return 0
        build_program(args.program, args.pspdev, args.out, *([args.sources] if args.sources else []))
    except (CorpusError, OSError, subprocess.SubprocessError) as error:
        parser.exit(1, f"homebrew corpus: {error}\n")
    print(f"Built {args.program}: {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
