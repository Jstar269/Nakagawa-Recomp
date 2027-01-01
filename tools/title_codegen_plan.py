#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Build a deterministic code-generation plan or AOT package from a title manifest.

The public manifest supplies source-owned title configuration. Private executable,
module, and PSP-header paths remain explicit command-line bindings and are never
written back to the manifest.

GENERIC TITLE CONTRACT (title-neutral, host-portable):
  - title identifier (manifest id) and kind
  - build identifier / game_name (portable, no .exe semantics)
  - executable base/entry and bss_metadata_source
  - codegen profile selection (none vs hst) and funcs_per_chunk
  - extra executable spans (title extra spans, portable)
  - guest module configuration (names and load addresses)
  - runtime fallback entry (from runtime_bindings or executable entry)
  - generated-output locations (build_dir/name derived, forward-slash portable)
  - optional title capabilities (runtime_bindings, disc, etc. when present)
  Rendered paths use forward slashes and no Windows drive or .exe semantics;
  the plan JSON itself is host-portable and requires no PowerShell/MSYS2/C:\\ paths.

HST PROFILE (isolated, not in generic planner):
  - HST disc identity and exact-disc-id policy (retail)
  - HST private-address values (0-base, synthetic-HST span, module addresses)
  - HST private-input expectations (psp-header, decrypted modules, ISO)
  - HST-specific routes/assets and compatibility defaults (HST codegen profile)
  These are validated only by the HST adapter (tools/title_manager_plan.ps1:
  Get-HstManifestMakeArgs) and never by the generic planner, which treats every
  manifest id as equal and fails closed on unknown fields rather than defaulting to HST.
"""

from __future__ import annotations

import argparse
from contextlib import ExitStack
import ctypes
import dataclasses
import hashlib
import json
import locale
import os
import platform
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from typing import TYPE_CHECKING, Any, Callable, Mapping

# The Windows embeddable Python runtime uses a fixed ``._pth`` search path and
# may omit the directory containing this script. Keep sibling tool imports
# available when the package builder launches this script from that runtime.
_TOOLS_DIRECTORY = str(Path(__file__).resolve().parent)
if _TOOLS_DIRECTORY not in sys.path:
    sys.path.insert(0, _TOOLS_DIRECTORY)

if TYPE_CHECKING:
    from .nk_core.package_cache import PackageCacheKey

import title_manifest

GAME_NAME_RE = re.compile(r"^[a-z0-9][a-z0-9._-]{0,63}$")
MIN_FUNCS_PER_CHUNK = 1
MAX_FUNCS_PER_CHUNK = 100_000
MANAGER_PLAN_VERSION = 1
PACKAGE_SCHEMA_VERSION = 3
BUILD_REPORT_SCHEMA_VERSION = 1
PACKAGE_FORMAT = "nakagawa-aot-package"
BUILD_REPORT_FORMAT = "nakagawa-build-report"
#: Balanced package builds never run more than this many Make jobs; Fastest lifts it.
PACKAGE_BUILD_MAX_JOBS = 8
#: The player's Settings > Build speed, passed to the planner in
#: ``PACKAGE_BUILD_SPEED_ENV``: ``background`` runs at most
#: ``PACKAGE_BUILD_BACKGROUND_JOBS`` jobs (the player also starts the build at low
#: priority), ``balanced`` is the automatic sizing, and ``fastest`` runs a job for every
#: logical CPU the free memory allows. Every speed keeps the memory budget.
PACKAGE_BUILD_SPEEDS = ("background", "balanced", "fastest")
PACKAGE_BUILD_SPEED_DEFAULT = "balanced"
PACKAGE_BUILD_SPEED_ENV = "NK_PACKAGE_BUILD_SPEED"
PACKAGE_BUILD_BACKGROUND_JOBS = 2
#: Memory one compile job may need: one cc1 compiling a large generated chunk peaked
#: at about 2.9 GB working set on the measured Hot Shots Tennis build.
PACKAGE_BUILD_JOB_BYTES = 3 * 1024**3
#: With size-bounded chunks (``CHUNK_TARGET_BYTES``) a job needs memory in proportion to
#: the chunk size. Measured on 4 MB generated units compiled at the package's -O1 (#2284,
#: gcc 16.2, peak commit of the one cc1 process): 485 to 531 MiB for five units of 4.01 to
#: 4.04 MB, and 189 MiB for a 0.9 MB unit, about 110 bytes per byte of C over a base near
#: 90 MiB. A job is given 200 bytes per byte of chunk target (763 MiB for 4 MB, 1.4 times
#: the largest measured), no less than PACKAGE_BUILD_MIN_JOB_BYTES (768 MiB, 1.45 times)
#: and no more than PACKAGE_BUILD_JOB_BYTES.
PACKAGE_BUILD_JOB_BYTES_PER_CHUNK_BYTE = 200
PACKAGE_BUILD_MIN_JOB_BYTES = 768 * 1024**2
#: A unit of its own for a body over the unit budget (#1730) grows at about 170 bytes per
#: byte of C (a body chained to 4 MB compiles at -O2 in 670 MB); it is budgeted at 256, with
#: no upper cap, when it exceeds the chunk target by this share (a chunk ends with the
#: function that crosses its target, so ordinary units run slightly over).
PACKAGE_BUILD_OVERSIZED_UNIT_BYTES_PER_BYTE = 256
PACKAGE_BUILD_OVERSIZED_UNIT_PERCENT = 125
#: Memory left for the player, the OS and everything else while a package builds. The
#: available-memory reading already excludes what other running programs hold.
PACKAGE_BUILD_RESERVED_BYTES = 2 * 1024**3
#: Overrides the computed job count and the build speed's (still clamped to
#: 1..PACKAGE_BUILD_MAX_JOBS).
PACKAGE_BUILD_JOBS_ENV = "NK_PACKAGE_JOBS"
#: Object-cache keys are taken by preprocessing each object's source, which peaked at
#: about 80 MB for the largest generated Hot Shots Tennis chunk: keying is bounded by
#: CPUs (one worker per logical CPU, no fixed ceiling), not by the compile memory that
#: limits Make jobs, and by the free memory at this much per worker.
#: A worker holds that one preprocessor process and the captured preprocessed text; it is
#: budgeted at 128 MiB (1.6 times the 80 MB peak).
OBJECT_KEY_WORKER_BYTES = 128 * 1024**2
#: When set, the package build appends ``{"completed": N, "total": M}`` lines to this
#: file while it compiles, one line each time another object finishes.
COMPILE_PROGRESS_FILE_ENV = "NK_COMPILE_PROGRESS_FILE"
COMPILE_PROGRESS_POLL_SECONDS = 0.5
#: A runtime-placed system library's own translation units (tools/codegen.py
#: shared_library_units): named by the module's bytes, never by the game, with ``_<n>``
#: when the module needs several. The same pattern as codegen.SHARED_LIBRARY_SOURCE_RE.
SHARED_LIBRARY_SOURCE_RE = re.compile(r"nk_lib_[0-9a-f]{16}(?:_[0-9]+)?\.c")
ROOT = Path(__file__).resolve().parents[1]

#: Manifest fields that carry no operational meaning and are therefore excluded
#: from the protected digest, so a prose edit never invalidates a build.
NON_OPERATIVE_FIELDS = frozenset({"notes"})


class TitleCodegenPlanError(ValueError):
    """Fail-closed plan construction error."""


class PackageRouteError(Exception):
    """A named, fail-closed package route error."""

    def __init__(self, code: str, message: str):
        super().__init__(message)
        self.code = code


class _MemoryStatusEx(ctypes.Structure):
    _fields_ = [
        ("dwLength", ctypes.c_uint32),
        ("dwMemoryLoad", ctypes.c_uint32),
        ("ullTotalPhys", ctypes.c_uint64),
        ("ullAvailPhys", ctypes.c_uint64),
        ("ullTotalPageFile", ctypes.c_uint64),
        ("ullAvailPageFile", ctypes.c_uint64),
        ("ullTotalVirtual", ctypes.c_uint64),
        ("ullAvailVirtual", ctypes.c_uint64),
        ("ullAvailExtendedVirtual", ctypes.c_uint64),
    ]


def available_physical_memory() -> int | None:
    """Return the physical memory available to a new process in bytes, or None if unknown.

    Windows reports it through ``GlobalMemoryStatusEx``; Linux through ``MemAvailable``
    (which counts reclaimable cache); other POSIX systems through free pages.
    """
    # sys.platform, not os.name: type checkers narrow on it, so ctypes.windll needs no cast.
    if sys.platform == "win32":
        status = _MemoryStatusEx()
        status.dwLength = ctypes.sizeof(_MemoryStatusEx)
        try:
            if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):
                return int(status.ullAvailPhys)
        except (AttributeError, OSError):
            pass
        return None
    try:
        with open("/proc/meminfo", encoding="ascii") as meminfo:
            for line in meminfo:
                if line.startswith("MemAvailable:"):
                    return int(line.split()[1]) * 1024
    except (OSError, ValueError, IndexError):
        pass
    if sys.platform == "darwin":
        try:
            proc = subprocess.run(
                ["vm_stat"], capture_output=True, text=True, check=False, timeout=5
            )
            if proc.returncode == 0 and proc.stdout:
                page_size = os.sysconf("SC_PAGE_SIZE")
                m_page = re.search(r"page size of (\d+) bytes", proc.stdout)
                if m_page:
                    page_size = int(m_page.group(1))
                reclaimable_keys = (
                    "Pages free:",
                    "Pages inactive:",
                    "Pages speculative:",
                    "Pages purgeable:",
                )
                pages = 0
                found_any = False
                for line in proc.stdout.splitlines():
                    for key in reclaimable_keys:
                        if line.startswith(key):
                            val = line[len(key):].strip().rstrip(".")
                            if val.isdigit():
                                pages += int(val)
                                found_any = True
                if found_any and page_size > 0:
                    return pages * page_size
        except (AttributeError, OSError, ValueError, subprocess.SubprocessError):
            pass
    try:
        return os.sysconf("SC_AVPHYS_PAGES") * os.sysconf("SC_PAGE_SIZE")
    except (AttributeError, OSError, ValueError):
        return None


def package_job_bytes(chunk_target_bytes: str | None) -> int:
    """Memory to allow one compile job, from the build's ``CHUNK_TARGET_BYTES``.

    No chunk target (count-based chunks, whose largest is unbounded) keeps the measured
    worst case, ``PACKAGE_BUILD_JOB_BYTES``.
    """
    try:
        target = int(str(chunk_target_bytes or "").strip())
    except ValueError:
        return PACKAGE_BUILD_JOB_BYTES
    if target <= 0:
        return PACKAGE_BUILD_JOB_BYTES
    return max(
        PACKAGE_BUILD_MIN_JOB_BYTES,
        min(PACKAGE_BUILD_JOB_BYTES, target * PACKAGE_BUILD_JOB_BYTES_PER_CHUNK_BYTE),
    )


def compile_job_bytes(chunk_target_bytes: str | None, largest_unit_bytes: int) -> int:
    """Memory to allow one compile job once the generated units exist.

    A unit is normally within ``CHUNK_TARGET_BYTES`` (plus the function that crosses it),
    but codegen gives a body larger than its unit budget a unit of its own (#1730), and
    gcc's memory grows with that unit at every level. Such a unit, clearly over the
    target, raises the budget to its own size at its own, higher rate, with no upper
    cap: past the host's free memory, the build runs one job.
    """
    budget = package_job_bytes(chunk_target_bytes)
    try:
        target = int(str(chunk_target_bytes or "").strip())
    except ValueError:
        target = 0
    if target <= 0:
        target = 4_000_000
    if largest_unit_bytes * 100 > target * PACKAGE_BUILD_OVERSIZED_UNIT_PERCENT:
        budget = max(budget, largest_unit_bytes * PACKAGE_BUILD_OVERSIZED_UNIT_BYTES_PER_BYTE)
    return budget


def _largest_generated_unit(build_dir: Path, game_name: str) -> int:
    """Bytes of the largest generated translation unit in ``build_dir``, 0 when none."""
    sizes = [path.stat().st_size for path in build_dir.glob(f"{game_name}_recomp_*.c")]
    sizes += [path.stat().st_size for path in build_dir.glob("nk_lib_*.c")
              if SHARED_LIBRARY_SOURCE_RE.fullmatch(path.name)]
    return max(sizes, default=0)


@dataclasses.dataclass(frozen=True)
class PackageBuildPlan:
    """The Make job count for a package build, why, and what bound it.

    ``limit`` names the real reason the count is what it is, so the player can tell the
    user: ``"override"`` (``NK_PACKAGE_JOBS``), ``"cpu"`` (the logical CPUs),
    ``"memory"`` (the free memory), ``"max"`` (``PACKAGE_BUILD_MAX_JOBS``, Balanced),
    ``"background"`` (``PACKAGE_BUILD_BACKGROUND_JOBS``), ``"unknown_memory"`` (no
    memory reading, so the fixed count of two) or ``"unknown_cpus"`` (no CPU count, so
    one job, which is not a statement about the PC). ``speed`` is the build speed it was
    planned for (``PACKAGE_BUILD_SPEEDS``).
    """

    jobs: int
    reason: str
    limit: str
    cpus: int
    available_bytes: int | None
    #: True when not even one job fits beside the reserve: the build still runs one job.
    memory_short: bool = False
    speed: str = PACKAGE_BUILD_SPEED_DEFAULT


def package_build_plan(
    *,
    cpu_count: int | None,
    available_bytes: int | None,
    override: str | None = None,
    job_bytes: int = PACKAGE_BUILD_JOB_BYTES,
    speed: str | None = None,
) -> PackageBuildPlan:
    """Choose the Make job count for a package build and say why and what bound it.

    Each job compiles one object, and the largest objects are generated chunks of
    translated game code. The count is what the available physical memory allows after
    keeping ``PACKAGE_BUILD_RESERVED_BYTES`` for everything else, at ``job_bytes`` per job
    (``package_job_bytes``; ``PACKAGE_BUILD_JOB_BYTES`` for count-based chunks), bounded by
    the logical CPUs and by ``PACKAGE_BUILD_MAX_JOBS``, and never below one job. When even
    one job does not fit, the build still runs one job and the plan says so
    (``memory_short``): a real shortage then shows as a compiler failure, not a silent
    skip. Unknown memory keeps the earlier fixed count of two. ``override``
    (``NK_PACKAGE_JOBS``) replaces the computed count but is still clamped to the same
    range.

    ``speed`` (``PACKAGE_BUILD_SPEEDS``) sets the cap on top of the memory and the CPUs:
    ``PACKAGE_BUILD_BACKGROUND_JOBS`` for Background, ``PACKAGE_BUILD_MAX_JOBS`` for
    Balanced (the default, and what an unknown speed gets), none for Fastest. No speed
    runs more jobs than the memory allows, and without a memory reading every speed
    keeps the fixed count of two (one without a CPU count).
    """
    cpus_known = bool(cpu_count and cpu_count > 0)
    cpus = cpu_count if cpu_count is not None and cpu_count > 0 else 1
    cpu_text = f"{cpus} logical CPUs" if cpus_known else "CPU count unknown"
    notes = ""
    if speed is None or not speed.strip():
        speed = PACKAGE_BUILD_SPEED_DEFAULT
    elif speed.strip() not in PACKAGE_BUILD_SPEEDS:
        notes += f"; ignored {PACKAGE_BUILD_SPEED_ENV}={speed.strip()!r}"
        speed = PACKAGE_BUILD_SPEED_DEFAULT
    else:
        speed = speed.strip()
    if override is not None and override.strip():
        try:
            requested = int(override.strip())
        except ValueError:
            requested = None
        if requested is not None:
            jobs = max(1, min(requested, PACKAGE_BUILD_MAX_JOBS))
            return PackageBuildPlan(
                jobs, f"{PACKAGE_BUILD_JOBS_ENV}={override.strip()} overrides the {speed} "
                f"build speed's job count{notes}", "override", cpus, available_bytes,
                speed=speed)
        notes += f"; ignored {PACKAGE_BUILD_JOBS_ENV}={override.strip()!r}"
    cap = {"background": PACKAGE_BUILD_BACKGROUND_JOBS,
           "balanced": PACKAGE_BUILD_MAX_JOBS}.get(speed)
    if available_bytes is None:
        jobs = max(1, min(cpus, 2))
        return PackageBuildPlan(
            jobs, f"{speed} build speed, {cpu_text}, available memory unknown{notes}",
            "unknown_cpus" if not cpus_known else "cpu" if cpus <= 2 else "unknown_memory",
            cpus, None, speed=speed)
    by_memory = (available_bytes - PACKAGE_BUILD_RESERVED_BYTES) // max(1, job_bytes)
    jobs = max(1, min(cpus, by_memory) if cap is None else min(cpus, by_memory, cap))
    # The binding limit is the smallest bound; the CPUs win a tie because more memory
    # would not add a job, and the memory wins over the speed's own cap.
    if not cpus_known:
        # One job is a stand-in for the missing count: name memory only when it binds too.
        limit = "memory" if by_memory <= jobs else "unknown_cpus"
    elif cpus <= jobs:
        limit = "cpu"
    elif by_memory <= jobs:
        limit = "memory"
    else:
        limit = "background" if speed == "background" else "max"
    reason = (f"{speed} build speed, {cpu_text}, "
              f"{available_bytes / 1024**3:.1f} GB memory available{notes}")
    short = by_memory < 1
    if short:
        reason += (f"; below the {(PACKAGE_BUILD_RESERVED_BYTES + job_bytes) / 1024**3:.1f} GB "
                   "one job needs beside the reserve, so one job runs and the compiler may "
                   "fail if memory runs out")
    return PackageBuildPlan(jobs, reason, limit, cpus, available_bytes, short, speed)


def package_build_jobs(
    *,
    cpu_count: int | None,
    available_bytes: int | None,
    override: str | None = None,
    job_bytes: int = PACKAGE_BUILD_JOB_BYTES,
    speed: str | None = None,
) -> tuple[int, str]:
    """``package_build_plan``'s job count and reason."""
    plan = package_build_plan(cpu_count=cpu_count, available_bytes=available_bytes,
                              override=override, job_bytes=job_bytes, speed=speed)
    return plan.jobs, plan.reason


def object_key_workers(
    cpu_count: int | None,
    *,
    available_bytes: int | None = None,
    speed: str | None = None,
    jobs: int | None = None,
) -> int:
    """Workers that take object-cache keys: one per logical CPU, within the memory budget.

    A key preprocesses one source file, which needs a small fraction of the memory a
    compile of that file needs, so a build that memory limits to one Make job still keys
    its objects on several CPUs. The count is still bounded the way the Make jobs are:
    by the free memory after ``PACKAGE_BUILD_RESERVED_BYTES``, at
    ``OBJECT_KEY_WORKER_BYTES`` a worker, never below one; without a memory reading, by
    the fixed two the job count falls back to. Background keeps to its ``jobs`` (at most
    ``PACKAGE_BUILD_BACKGROUND_JOBS``), so it does not take every CPU. No other fixed
    ceiling applies.
    """
    cpus = cpu_count if cpu_count and cpu_count > 0 else 1
    if available_bytes is None:
        workers = min(cpus, 2)
    else:
        workers = min(cpus, max(1, (available_bytes - PACKAGE_BUILD_RESERVED_BYTES)
                                // OBJECT_KEY_WORKER_BYTES))
    if speed is not None and speed.strip() == "background":
        workers = min(workers, max(1, min(jobs if jobs is not None
                                          else PACKAGE_BUILD_BACKGROUND_JOBS,
                                          PACKAGE_BUILD_BACKGROUND_JOBS)))
    return max(1, workers)


def _host_package_build_plan(chunk_target_bytes: str | None = None,
                             largest_unit_bytes: int = 0) -> PackageBuildPlan:
    return package_build_plan(
        cpu_count=os.process_cpu_count(),
        available_bytes=available_physical_memory(),
        override=os.environ.get(PACKAGE_BUILD_JOBS_ENV),
        job_bytes=compile_job_bytes(chunk_target_bytes, largest_unit_bytes),
        speed=os.environ.get(PACKAGE_BUILD_SPEED_ENV),
    )


def _host_package_build_jobs(chunk_target_bytes: str | None = None,
                             largest_unit_bytes: int = 0) -> tuple[int, str]:
    plan = _host_package_build_plan(chunk_target_bytes, largest_unit_bytes)
    return plan.jobs, plan.reason


def _compile_steps(
    build_dir: Path, executable: Path, font_dir: Path, began_ns: int, ended_ns: int
) -> tuple[dict[str, float], str]:
    """How long the parts of ``make compile`` took, read from the times of the files it wrote.

    Make writes the link's object list when every object and font is there and then links, so that
    list ends the compiling and the executable ends the link; the copy step follows, until Make
    ends (``ended_ns``). A list from an earlier build means that nothing was linked. The second
    value says how many fonts were made beside the compiling, and when the last one was ready.
    """
    def written(path: Path) -> int:
        try:
            return path.stat().st_mtime_ns
        except OSError:
            return 0

    linking = written(build_dir / "link-objects.rsp")
    if linking < began_ns:
        steps = {"compile": ended_ns - began_ns}
    else:
        linked = max(linking, written(executable))
        steps = {"compile": linking - began_ns, "link": linked - linking, "copy": ended_ns - linked}
    fonts = [made for made in map(written, font_dir.glob("*.pgf")) if made >= began_ns]
    note = (f"{len(fonts)} fonts made beside the compiling, the last after "
            f"{(max(fonts) - began_ns) / 1e9:.1f} s" if fonts else "no fonts made")
    return {name: max(0, spent) / 1e9 for name, spent in steps.items()}, note


def _build_times_line(steps: Mapping[str, float], fonts: str, plan: PackageBuildPlan) -> str:
    """The build log's one line on where the time went and what bound the compile jobs (#4265)."""
    spent = ", ".join(f"{name} {seconds:.1f} s" for name, seconds in steps.items())
    return (f"PACKAGE_BUILD_TIMES: {spent}, total {sum(steps.values()):.1f} s; {fonts}; "
            f"{plan.jobs} compile jobs (limit: {plan.limit})")


def _make_build_targets(*, native_only: bool, aot_stage: bool = False) -> tuple[str, ...]:
    """Return the Make targets a package build runs, in order.

    A generated-code stage runs only the generation phase (``pipeline``); a build of
    already generated C runs only the compile phase; any other build runs both, one
    after the other as ``make all`` would, so the compile phase starts with every
    generated chunk on disk and its object count known.
    """
    if aot_stage:
        return ("pipeline",)
    if native_only:
        return ("compile",)
    return ("pipeline", "compile")


def _make_build_command(
    make_executable: str, target: str, *, jobs: int, dry_run: bool = False,
    make_overrides: tuple[str, ...] = (),
) -> list[str]:
    command = [make_executable, "--no-print-directory", f"-j{jobs}"]
    if dry_run:
        command.append("-n")
    command.extend(make_overrides)
    command.append(target)
    return command


def planned_compile_objects(dry_run_output: str, cwd: Path) -> list[Path]:
    """Return the objects a ``make -n`` listing compiles, in order and without repeats."""
    from nk_core import package_cache

    objects: list[Path] = []
    seen: set[Path] = set()
    logical = re.sub(r"\\\r?\n", " ", dry_run_output)
    for line in logical.splitlines():
        command = package_cache.parse_compile_command(line)
        if command is None:
            continue
        path = _object_path(command.output, cwd)
        if path not in seen:
            seen.add(path)
            objects.append(path)
    return objects


def _object_state(path: Path) -> tuple[int, int] | None:
    try:
        stat = path.stat()
    except OSError:
        return None
    return stat.st_mtime_ns, stat.st_size


class CompileProgressCounter:
    """Count the planned objects that have been written since the counter started.

    An object counts once it differs from its state at the start and is not empty: the
    assembler creates an object only after the compiler proper finishes, and fills it
    when it closes it, so an empty or unchanged object is still in flight.
    """

    def __init__(self, objects: list[Path]):
        self.objects = list(objects)
        self._initial = {path: _object_state(path) for path in self.objects}

    @property
    def total(self) -> int:
        return len(self.objects)

    def completed(self) -> int:
        count = 0
        for path in self.objects:
            state = _object_state(path)
            if state is not None and state[1] > 0 and state != self._initial[path]:
                count += 1
        return count


def _write_compile_progress(
    progress_file: Path, completed: int, total: int, load: dict[str, Any]
) -> OSError | None:
    row = {"completed": completed, "total": total, **load}
    try:
        with progress_file.open("a", encoding="utf-8") as stream:
            stream.write(json.dumps(row) + "\n")
    except OSError as exc:
        return exc
    return None


def _compile_progress_warning(exc: OSError) -> str:
    """Fixed ASCII warning with no path and no compiler/linker diagnostic tokens."""
    kind = type(exc).__name__.encode("ascii", "replace").decode("ascii")
    return f"COMPILE_PROGRESS: progress updates stopped ({kind})."


def _run_make_with_progress(
    command: list[str],
    *,
    cwd: Path,
    env: dict[str, str],
    counter: CompileProgressCounter,
    progress_file: Path,
    jobs: int,
    cpus: int,
    plan: PackageBuildPlan | None = None,
    poll_seconds: float = COMPILE_PROGRESS_POLL_SECONDS,
) -> int:
    """Run Make, appending a progress line each time the finished-object count changes.

    Each line also carries the job count and the logical CPUs, and, from ``plan``, the
    build speed, what bound the job count (``limit``) and the free memory then, so the
    player can say how much of the PC the build is using and why. After the first
    progress write fails, progress updates stop for the rest of the run, Make is
    always waited for, and one fixed path-free ASCII notice is written after Make
    exits without letting stdout errors fail the build.
    """
    load: dict[str, Any] = {"jobs": jobs, "cpus": cpus}
    if plan is not None:
        load["limit"] = plan.limit
        load["speed"] = plan.speed
        if plan.available_bytes is not None:
            load["free_gb"] = round(plan.available_bytes / 1024**3, 1)
    last = 0
    progress_warning: str | None = None

    def record_progress(completed: int) -> None:
        nonlocal progress_warning
        if progress_warning is not None:
            return
        exc = _write_compile_progress(progress_file, completed, counter.total, load)
        if exc is not None:
            progress_warning = _compile_progress_warning(exc)

    def emit_progress_warning() -> None:
        if progress_warning is None:
            return
        try:
            print(progress_warning, flush=True)
        except (OSError, ValueError):
            pass

    record_progress(0)
    process = subprocess.Popen(command, cwd=cwd, env=env)
    returncode: int | None = None
    try:
        while True:
            if progress_warning is not None:
                returncode = process.wait()
                break
            try:
                returncode = process.wait(timeout=poll_seconds)
            except subprocess.TimeoutExpired:
                returncode = None
            completed = counter.completed()
            if completed != last:
                last = completed
                record_progress(completed)
            if returncode is not None:
                break
    finally:
        if returncode is None:
            process.wait()
    emit_progress_warning()
    return returncode


def _object_path(text: str, cwd: Path) -> Path:
    path = Path(text)
    return path if path.is_absolute() else cwd / path


class CompiledObjectReuse:
    """Take planned objects from the shared object cache, and store the ones Make compiles.

    Every key is taken before Make runs, from the preprocessed source as it is then. An
    object Make compiles is stored only when its key, taken again after the build, is
    unchanged: a header Make regenerated mid-build can never file an object under the
    key of the source it replaced. Any key that cannot be taken is simply a miss.

    A system library's object (``nk_lib_*.o``) goes to ``library_cache`` instead, the
    shared library cache the player's Settings can turn off and clear; without one,
    library objects are compiled and kept out of every cache.
    """

    def __init__(
        self,
        cache: Any,
        commands: list[Any],
        *,
        cwd: Path,
        env: dict[str, str],
        build_dir: str,
        jobs: int,
        library_cache: Any = None,
        key_workers: int | None = None,
    ):
        self.cache = cache
        self.library_cache = library_cache
        self.cwd = cwd
        self.commands = [command for command in commands if self.cache_for(command) is not None]
        self.libraries = [command for command in commands if self.is_library(command)]
        self.env = env
        self.build_dir = build_dir
        self.jobs = max(1, jobs)
        # Keys preprocess, they do not compile: their worker count is not the Make job count.
        self.key_workers = max(1, key_workers if key_workers is not None else self.jobs)
        self.keys: dict[Path, str] = {}
        self.reused: list[Path] = []
        self.damaged = 0
        self._identities: dict[str, str | None] = {}

    @classmethod
    def from_dry_run(
        cls, cache: Any, dry_run_output: str, **kwargs: Any
    ) -> "CompiledObjectReuse":
        from nk_core import package_cache

        commands = []
        seen: set[Path] = set()
        # make -n prints a recipe line continued with a backslash as it is written.
        logical = re.sub(r"\\\r?\n", " ", dry_run_output)
        for line in logical.splitlines():
            command = package_cache.parse_compile_command(line)
            if command is None:
                continue
            path = _object_path(command.output, kwargs["cwd"])
            if path not in seen:
                seen.add(path)
                commands.append(command)
        return cls(cache, commands, **kwargs)

    @property
    def total(self) -> int:
        return len(self.commands)

    @staticmethod
    def is_library(command: Any) -> bool:
        return bool(SHARED_LIBRARY_SOURCE_RE.fullmatch(Path(command.source).name))

    def cache_for(self, command: Any) -> Any:
        return self.library_cache if self.is_library(command) else self.cache

    def library_name(self, command: Any) -> str:
        """The module a library object was translated from, from its source's banner."""
        try:
            with _object_path(command.source, self.cwd).open(encoding="ascii") as source:
                head = [source.readline() for _ in range(2)]
        except (OSError, UnicodeDecodeError):
            head = []
        match = re.fullmatch(r"/\* system library (\S+) \*/\n?", head[1] if len(head) > 1 else "")
        return match.group(1) if match else Path(command.source).name

    def _key(self, command: Any) -> str | None:
        if TYPE_CHECKING:
            from .nk_core import package_cache
        else:
            from nk_core import package_cache

        identity = self._identities.get(command.argv[0])
        if identity is None:
            return None
        try:
            # The preprocess run writes the dependency file beside the object.
            _object_path(command.output, self.cwd).parent.mkdir(parents=True, exist_ok=True)
            completed = subprocess.run(
                package_cache.preprocess_command(command),
                cwd=self.cwd,
                env=self.env,
                capture_output=True,
                check=False,
            )
        except OSError:
            return None
        if completed.returncode != 0:
            return None
        return package_cache.object_cache_key(
            command,
            compiler_identity_text=identity,
            build_dir=self.build_dir,
            preprocessed=completed.stdout,
        )

    def _keys(self, commands: list[Any]) -> list[str | None]:
        from concurrent.futures import ThreadPoolExecutor
        from nk_core import package_cache

        for compiler in {command.argv[0] for command in commands}:
            if compiler not in self._identities:
                self._identities[compiler] = package_cache.object_compiler_identity(
                    compiler, environment=self.env
                )
        with ThreadPoolExecutor(max_workers=self.key_workers) as pool:
            return list(pool.map(self._key, commands))

    def fetch(self) -> list[Path]:
        """Place every cached object before Make runs; return the objects placed."""
        for command, key in zip(self.commands, self._keys(self.commands), strict=True):
            if key is None:
                continue
            path = _object_path(command.output, self.cwd)
            self.keys[path] = key
            cache = self.cache_for(command)
            damaged_before = cache.damaged
            if cache.fetch(key, path):
                self.reused.append(path)
            self.damaged += cache.damaged - damaged_before
        return list(self.reused)

    def library_report(self) -> list[str]:
        """One build-log line per system library: reused, compiled, or not shared.

        A library cut into several translation units (#1730) still gets one line.
        """
        reused = set(self.reused)
        # Keyed by the module's bytes (nk_lib_<fnv>), not its file name: two modules of one
        # name are two libraries.
        units: dict[str, tuple[str, list[bool]]] = {}
        for command in self.libraries:
            module = re.sub(r"_[0-9]+$", "", Path(command.source).stem)
            _name, hits = units.setdefault(module, (self.library_name(command), []))
            hits.append(_object_path(command.output, self.cwd) in reused)
        lines = []
        for name, hits in units.values():
            if self.library_cache is None:
                lines.append(f"SHARED_LIBRARY: {name} compiled for this game only (sharing is off)")
            elif all(hits):
                lines.append(f"SHARED_LIBRARY: reused {name}")
            elif not any(hits):
                lines.append(f"SHARED_LIBRARY: compiling {name}")
            else:
                lines.append(f"SHARED_LIBRARY: compiling {name} "
                             f"({hits.count(False)} of {len(hits)} units; the rest reused)")
        return lines

    def store(self) -> int:
        """Store each object Make compiled whose inputs did not change mid-build."""
        reused = set(self.reused)
        missed = [
            command
            for command in self.commands
            if _object_path(command.output, self.cwd) in self.keys
            and _object_path(command.output, self.cwd) not in reused
        ]
        stored = 0
        for command, key in zip(missed, self._keys(missed), strict=True):
            path = _object_path(command.output, self.cwd)
            if key is not None and key == self.keys[path] and \
                    self.cache_for(command).store(key, path):
                stored += 1
        return stored


def _object_cache_from_environment(env: dict[str, str], name: str) -> Any:
    """The cache the caller named in ``name``, removed from Make's environment."""
    from nk_core import package_cache

    root = env.pop(name, "")
    return package_cache.ObjectCache(root) if root else None


def _text_engine_not_used(listing: str, env: Mapping[str, str]) -> Path | None:
    """The toolchain whose SDL3_ttf a Windows build leaves out, although it is there (#5682)."""
    if sys.platform != "win32" or "-DNK_UI_WITH_SDL3" not in listing or "-DNK_UI_WITH_SDL_TTF" in listing:
        return None
    compiler = shutil.which("gcc", path=env.get("PATH"))
    if compiler is None:
        return None
    toolchain = Path(os.path.realpath(compiler)).parent.parent
    return toolchain if (toolchain / "include" / "SDL3_ttf" / "SDL_ttf.h").is_file() else None


def _run_compile_phase(
    make_executable: str,
    *,
    env: dict[str, str],
    jobs: int,
    progress_file: Path | None,
    object_cache: Any,
    build_dir: str,
    library_cache: Any = None,
    cwd: Path = ROOT,
    plan: PackageBuildPlan | None = None,
    make_overrides: tuple[str, ...] = (),
    make_ended: Callable[[], None] | None = None,
) -> int:
    """Run ``make compile``, reusing cached objects and counting the ones it compiles.

    ``make_ended`` is called when Make has ended, before the new objects are stored in the cache.
    """
    from nk_core import package_cache

    command = _make_build_command(make_executable, "compile", jobs=jobs, make_overrides=make_overrides)
    if object_cache is not None:
        # Generated headers first, so every object can be keyed before Make compiles it.
        prepared = subprocess.run(
            _make_build_command(make_executable, "compile-inputs", jobs=jobs, make_overrides=make_overrides),
            cwd=cwd,
            env=env,
            check=False,
        )
        if prepared.returncode != 0:
            return prepared.returncode
    planned = subprocess.run(
        _make_build_command(make_executable, "compile", jobs=jobs, dry_run=True, make_overrides=make_overrides),
        cwd=cwd,
        env=env,
        capture_output=True,
        # On Windows, Make writes in the PC's code page. Every folder has a plain name there, so a
        # byte that does not decode is in a text nothing below reads. Elsewhere Make writes a
        # folder's own bytes, whatever the locale is, and Python names files the same way (#5959).
        encoding=locale.getencoding() if os.name == "nt" else sys.getfilesystemencoding(),
        errors="replace" if os.name == "nt" else sys.getfilesystemencodeerrors(),
        check=False,
    )
    listing = planned.stdout if planned.returncode == 0 else ""
    text_engine = _text_engine_not_used(listing, env)
    if text_engine is not None:
        print(f"BUILD_OPTION_MISSING: SDL3_ttf is installed in {text_engine}, but Make did not find it "
              "there. This game is built without the text of its pause menu and messages.", flush=True)
    objects = planned_compile_objects(listing, cwd)
    reuse = None
    if object_cache is not None and listing:
        reuse = CompiledObjectReuse.from_dry_run(
            object_cache, listing, cwd=cwd, env=env, build_dir=build_dir, jobs=jobs,
            library_cache=library_cache,
            key_workers=object_key_workers(
                os.process_cpu_count(),
                available_bytes=available_physical_memory(),
                speed=plan.speed if plan is not None
                else os.environ.get(PACKAGE_BUILD_SPEED_ENV),
                jobs=jobs),
        )
        reused = set(reuse.fetch())
        print(f"OBJECT_CACHE: reused {len(reused)} of {len(objects)} objects", flush=True)
        if reuse.damaged:
            print(f"OBJECT_CACHE: replacing {reuse.damaged} damaged "
                  f"object{'' if reuse.damaged == 1 else 's'}", flush=True)
        for line in reuse.library_report():
            print(line, flush=True)
        objects = [path for path in objects if path not in reused]
        if objects:
            names = " ".join(path.name for path in objects)
            print(f"OBJECT_CACHE: compiling {names}", flush=True)
    if progress_file is not None and objects:
        returncode = _run_make_with_progress(
            command,
            cwd=cwd,
            env=env,
            counter=CompileProgressCounter(objects),
            progress_file=progress_file,
            jobs=jobs,
            cpus=os.process_cpu_count() or 1,
            plan=plan,
        )
    else:
        returncode = subprocess.run(command, cwd=cwd, env=env, check=False).returncode
    if make_ended is not None:
        make_ended()
    if returncode == 0 and reuse is not None:
        stored = reuse.store()
        pruned = 0
        try:
            limit = package_cache.object_cache_limit(env)
            for cache in (object_cache, library_cache):
                pruned += cache.prune(limit) if cache is not None else 0
        except package_cache.PackageCacheError as exc:
            print(f"OBJECT_CACHE: not pruned: {exc}", flush=True)
        print(f"OBJECT_CACHE: stored {stored} objects, pruned {pruned}", flush=True)
    return returncode


def compute_protected_digest(manifest: dict[str, Any]) -> str:
    """Return the deterministic digest of a manifest's operational semantics.

    The digest is taken over the *validated, canonically serialized* manifest with
    the free-text ``notes`` removed. Because validation normalizes ordering, numeric
    types, and optional fields before serialization, the digest depends only on
    meaning: key order, whitespace, and line endings in the source file cannot move
    it, while any operative mutation does. Validation also rejects unknown fields
    outright, so nothing operative can slip past the digest unnoticed. Text is
    compared by its exact UTF-8 bytes (no Unicode re-composition), so two spellings
    that merely *look* alike are treated as different contracts rather than equal.
    """
    normalized = title_manifest.validate_manifest(manifest)
    protected = {
        key: value for key, value in normalized.items() if key not in NON_OPERATIVE_FIELDS
    }
    rendered = json.dumps(
        protected, ensure_ascii=False, sort_keys=True, separators=(",", ":")
    )
    return hashlib.sha256(rendered.encode("utf-8")).hexdigest()


def _path_text(value: Path, label: str) -> str:
    rendered = str(value).replace("\\", "/")
    if not rendered or rendered in {".", ".."}:
        raise TitleCodegenPlanError(f"{label} must identify a file or directory")
    if any(ord(char) < 0x20 for char in rendered):
        raise TitleCodegenPlanError(f"{label} must not contain control characters")
    return rendered


def _required_path(value: Path | None, label: str) -> Path:
    if value is None:
        raise TitleCodegenPlanError(f"{label} is required")
    _path_text(value, label)
    return value


def _hex(value: int) -> str:
    return f"0x{value:08x}"


def _make_address(value: int) -> str:
    """Render a Make address exactly as the existing manager does for HST."""
    return str(value) if value == 0 else _hex(value)


def _resolve_run_entry(normalized: dict[str, Any]) -> int:
    """The guest address a run of this title starts at.

    A title whose real entry is not compiled names a fallback entry in its runtime
    bindings; the runtime already consumes that same binding through
    ``sr_title_config_fallback_entry()``. Where one is configured it is what a run must
    start at, so the manager can read it from here instead of carrying its own copy.

    Note this cannot be replaced by "pass the ELF entry and let the runtime fall back":
    ``sr_lookup`` treats 0 as a first-class key (``src/rt/dispatch_table.h`` -- an image
    based at 0 has a real function at address 0), so an entry of 0 resolves rather than
    missing, and the runtime's fallback never fires.
    """
    bindings = normalized.get("runtime_bindings") or {}
    fallback = bindings.get("fallback_entry")
    if fallback is not None:
        return int(fallback)
    return int(normalized["executable"]["entry"])


def _resolve_codegen_profile(
    manifest: dict[str, Any], requested: str | None
) -> str:
    """Resolve a profile, making a manifest declaration authoritative."""
    declared = manifest.get("codegen_profile")
    if declared is not None:
        if requested is not None and requested != declared:
            raise TitleCodegenPlanError(
                "codegen profile conflicts with the manifest "
                f"(requested {requested!r}, manifest {declared!r})"
            )
        returned: str = declared
        return returned
    if requested is None:
        raise TitleCodegenPlanError(
            "codegen_profile is absent from the manifest; an explicit profile is required"
        )
    return requested


def _span_environment(manifest: dict[str, Any]) -> dict[str, str]:
    """Project executable addresses and spans into analyzer/make environment.

    GENERIC: GAME_BASE, GAME_ENTRY, and the extra-span rendering are derived
    solely from the validated manifest's executable block.  No HST constant is
    consulted; an empty span set renders as the empty string, not an inherited HST default.

    TITLE_EXTRA_SPANS is the sole host-portable key carrying the rendering.
    No title-specific environment alias is emitted.
    """
    executable = manifest["executable"]
    base = executable["base"]
    spans = executable["extra_executable_spans"]
    rendered = ":".join(f"{_hex(span['start'])},{_hex(span['end'])}" for span in spans)
    return {
        **({"GAME_RAM_MIB": str(executable["ram_mib"])} if "ram_mib" in executable else {}),
        "GAME_BASE": _hex(base),
        "GAME_ENTRY": _hex(executable["entry"]),
        "TITLE_EXTRA_SPANS": rendered,
    }


def build_plan(
    manifest: dict[str, Any],
    *,
    game_name: str,
    game_elf: Path,
    build_dir: Path,
    module_dir: Path | None = None,
    psp_header: Path | None = None,
    codegen_profile: str | None = None,
    include_optional_modules: set[str] | None = None,
    funcs_per_chunk: int = 2000,
    python_command: str = "python",
) -> dict[str, Any]:
    manifest = title_manifest.validate_manifest(manifest)
    if not GAME_NAME_RE.fullmatch(game_name):
        raise TitleCodegenPlanError("game_name is not a portable identifier")
    codegen_profile = _resolve_codegen_profile(manifest, codegen_profile)
    if codegen_profile not in {"none", "hst"}:
        raise TitleCodegenPlanError(
            f"unsupported codegen profile for the current generator: {codegen_profile}"
        )
    if type(funcs_per_chunk) is not int or not (
        MIN_FUNCS_PER_CHUNK <= funcs_per_chunk <= MAX_FUNCS_PER_CHUNK
    ):
        raise TitleCodegenPlanError(
            f"funcs_per_chunk must be in range {MIN_FUNCS_PER_CHUNK}..{MAX_FUNCS_PER_CHUNK}"
        )
    if not python_command or python_command != python_command.strip():
        raise TitleCodegenPlanError("python_command must be a non-empty trimmed string")
    if any(ord(char) < 0x20 for char in python_command):
        raise TitleCodegenPlanError("python_command must not contain control characters")

    executable = manifest["executable"]
    metadata_source = executable["bss_metadata_source"]
    if metadata_source == "psp-header":
        psp_header = _required_path(psp_header, "psp_header")
    elif psp_header is not None:
        raise TitleCodegenPlanError(
            f"psp_header is incompatible with bss_metadata_source={metadata_source!r}"
        )

    requested_optional = include_optional_modules or set()
    if any(not isinstance(name, str) for name in requested_optional):
        raise TitleCodegenPlanError("optional module selections must be strings")
    available_optional = {
        module["name"] for module in manifest["modules"]
        if module["role"] == "optional-guest-prx"
    }
    unknown_optional = sorted(requested_optional - available_optional)
    if unknown_optional:
        raise TitleCodegenPlanError(
            "unknown optional module(s): " + ", ".join(unknown_optional)
        )
    guest_modules = _selected_guest_modules(manifest, requested_optional)
    if guest_modules:
        module_dir = _required_path(module_dir, "module_dir")
        if "@" in _path_text(module_dir, "module_dir"):
            raise TitleCodegenPlanError("module_dir must not contain '@'")
    elif module_dir is not None:
        raise TitleCodegenPlanError(
            "module_dir was provided but no guest modules were selected"
        )

    game_elf_text = _path_text(game_elf, "game_elf")
    build_dir_text = _path_text(build_dir, "build_dir")
    build_prefix = Path(build_dir_text) / game_name
    base_text = _hex(executable["base"])
    if codegen_profile == "hst" and executable["base"] != 0:
        raise TitleCodegenPlanError(
            "the hst codegen profile requires a zero-based executable"
        )
    codegen = [
        python_command,
        "tools/codegen.py",
        game_elf_text,
        _path_text(build_prefix.with_name(f"{game_name}_recomp.c"), "codegen_output"),
        f"--base={base_text}",
    ]
    if codegen_profile != "none":
        codegen.append(f"--profile={codegen_profile}")
    for module in guest_modules:
        assert module_dir is not None
        codegen.append(
            "--extra-elf="
            f"{_path_text(module_dir / module['name'], 'module_path')}"
            f"@{_module_placement_text(module)}"
        )
    codegen.append(f"--funcs-per-chunk={funcs_per_chunk}")

    prxload = [
        python_command,
        "tools/prxload.py",
        game_elf_text,
        base_text,
    ]
    if psp_header is not None:
        prxload.append(f"--psp-header={_path_text(psp_header, 'psp_header')}")
    image_output = build_prefix.with_name(f"{game_name}_image.bin")
    prxload.append(f"--out={_path_text(image_output, 'image_output')}")

    imports = [
        python_command,
        "tools/imports.py",
        game_elf_text,
        base_text,
        "--toml="
        f"{_path_text(build_prefix.with_name(f'{game_name}_imports.toml'), 'imports_output')}",
    ]

    return {
        "schema_version": 1,
        "title_manifest_id": manifest["id"],
        "game_name": game_name,
        "game_base": executable["base"],
        "game_entry": executable["entry"],
        "codegen_profile": codegen_profile,
        "bss_metadata_source": metadata_source,
        "environment": _span_environment(manifest),
        "commands": {
            "prxload": prxload,
            "codegen": codegen,
            "imports": imports,
        },
    }


def _module_placement_text(module: dict[str, Any]) -> str:
    """The codegen/package spelling of a guest module's placement: its fixed load
    address, or ``runtime`` for a module the guest allocator places when the game
    loads it (translated position-independently)."""
    if module.get("placement") == "runtime":
        return "runtime"
    return _hex(module["load_address"])


def _manager_module(module: dict[str, Any]) -> dict[str, Any]:
    if module.get("placement") == "runtime":
        return {"name": module["name"], "placement": "runtime"}
    return {"name": module["name"], "load_address": module["load_address"]}


def build_manager_plan(
    manifest: dict[str, Any],
    *,
    game_name: str,
    game_elf: Path,
    build_dir: Path,
    module_dir: Path | None = None,
    psp_header: Path | None = None,
    codegen_profile: str | None = None,
    include_optional_modules: set[str] | None = None,
    funcs_per_chunk: int = 2000,
    python_command: str = "python",
) -> dict[str, Any]:
    """Return the bounded, path-minimal contract consumed by the manager.

    The existing codegen plan remains the source of truth for manifest semantics. This
    adapter intentionally omits command vectors and private paths so a manager diagnostic
    cannot accidentally turn a local plan into a public binding manifest.
    """
    normalized = title_manifest.validate_manifest(manifest)
    effective_profile = _resolve_codegen_profile(normalized, codegen_profile)
    codegen_plan = build_plan(
        normalized,
        game_name=game_name,
        game_elf=game_elf,
        build_dir=build_dir,
        module_dir=module_dir,
        psp_header=psp_header,
        codegen_profile=effective_profile,
        include_optional_modules=include_optional_modules,
        funcs_per_chunk=funcs_per_chunk,
        python_command=python_command,
    )
    executable = normalized["executable"]
    requested_optional = include_optional_modules or set()
    selected_guest = _selected_guest_modules(normalized, requested_optional)
    required_guest = [module for module in selected_guest if module["required"]]
    optional_guest = [module for module in selected_guest if not module["required"]]
    build_dir_text = _path_text(build_dir, "build_dir")
    return {
        "plan_version": MANAGER_PLAN_VERSION,
        "plan_kind": "title-manager-build",
        "protected_digest": compute_protected_digest(normalized),
        "title_manifest_id": normalized["id"],
        "title_kind": normalized["kind"],
        "game_name": game_name,
        "game_base": executable["base"],
        "game_entry": executable["entry"],
        "codegen_profile": effective_profile,
        "bss_metadata_source": executable["bss_metadata_source"],
        "disc": normalized.get("disc"),
        "extra_executable_spans": executable["extra_executable_spans"],
        "required_guest_modules": [_manager_module(module) for module in required_guest],
        "optional_guest_modules": [_manager_module(module) for module in optional_guest],
        "private_binding_requirements": {
            "game_elf": True,
            "module_dir": bool(selected_guest),
            "psp_header": executable["bss_metadata_source"] == "psp-header",
        },
        # The guest address the RUNTIME is started at, which is not the same question as
        # the executable's ELF entry. HST's real entry is not compiled -- the analyzer
        # treats its first instruction as an HLE boundary -- so a run starts at the
        # title's configured fallback entry instead. That value already has an owner:
        # runtime_bindings.fallback_entry, the same binding src/rt/title_config.c
        # compiles in. Projecting it here is what lets the manager stop carrying a
        # hardcoded copy of it.
        #
        # Falling back to executable.entry is NOT a title default: with no
        # runtime_bindings block there is no configured fallback, and the ELF entry is
        # the only thing a generic title can be started at.
        "run_entry": _make_address(_resolve_run_entry(normalized)),
        "environment": codegen_plan["environment"],
        "make": {
            "game_name": game_name,
            "game_base": _make_address(executable["base"]),
            "game_entry": _make_address(executable["entry"]),
            "codegen_profile_arg": (
                f"--profile={effective_profile}" if effective_profile != "none" else ""
            ),
            "build_dir": build_dir_text,
            "funcs_per_chunk": funcs_per_chunk,
        },
    }


def canonical_json(value: dict[str, Any]) -> str:
    return json.dumps(value, sort_keys=True, separators=(",", ":")) + "\n"


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


_MAKE_UNSAFE_PATH_CHARS = "$%#&|<>^',\";`()=[]{}*?\\"


def _make_unsafe(rendered: str) -> bool:
    if any(char.isspace() or char in _MAKE_UNSAFE_PATH_CHARS for char in rendered):
        return True
    return _needs_plain_name(rendered)


def _require_make_safe(path: Path, label: str) -> Path:
    """Refuse a path the Make recipes cannot carry, exactly as it is written.

    The path is checked without resolving it. A path staged in, or derived from,
    the Make-safe build root may be an 8.3 short-path form, and Path.resolve()
    on Windows expands that alias back to the long name with its spaces.
    """
    rendered = path.as_posix()
    if any(ord(char) < 0x20 for char in rendered):
        raise PackageRouteError("PACKAGE_INVALID_PATH", f"{label} contains a control character")
    if _make_unsafe(rendered):
        raise PackageRouteError(
            "PACKAGE_UNSUPPORTED_PATH",
            f"{label} {rendered!r} contains spaces or characters the Make recipes cannot "
            "quote; choose a location without them",
        )
    return path


def _absolute_path(path: Path, label: str, *, make_safe: bool = True) -> Path:
    try:
        resolved = path.resolve()
    except OSError as exc:
        raise PackageRouteError("PACKAGE_INVALID_PATH", f"{label}: {exc}") from exc
    if any(ord(char) < 0x20 for char in resolved.as_posix()):
        raise PackageRouteError("PACKAGE_INVALID_PATH", f"{label} contains a control character")
    if make_safe:
        _require_make_safe(resolved, label)
    return resolved


def _make_safe_directory(path: Path, label: str, *, link_dir: Path | None = None) -> Path:
    """Return a Make-safe name for an input directory that is read in place.

    A directory is not copied the way a file input is staged, so a spaced one
    is named by its Windows 8.3 short-path form, or without one by a link in
    ``link_dir``, a folder of this build. With no safe form it is refused
    rather than word-split by a recipe.
    """
    resolved = _absolute_path(path, label, make_safe=False)
    if not _make_unsafe(resolved.as_posix()):
        return resolved
    short = _windows_short_path(resolved)
    if _needs_plain_name(resolved.as_posix()):
        short = _plain_name(resolved)
    if short is not None and not _make_unsafe(short.as_posix()):
        # Not resolved again: that would expand the alias back to the spaced name.
        return short
    if link_dir is not None:
        link = _directory_link(resolved, link_dir / "data-root")
        if link is not None:
            return link
    # 8.3 short names exist only on Windows, so name what applies on this host.
    no_safe_form = (
        "it has no 8.3 short name without them"
        if os.name == "nt"
        else "it is read in place and this platform has no short form to use instead"
    )
    raise PackageRouteError(
        "PACKAGE_UNSUPPORTED_PATH",
        f"{label} {resolved.as_posix()!r} contains spaces or characters the Make recipes "
        f"cannot quote, and {no_safe_form}; move it to a location without them",
    )


def _directory_link(target: Path, link: Path) -> Path | None:
    """``link`` leading to ``target``: a junction on Windows, which needs no special right."""
    try:
        if sys.platform == "win32":
            import _winapi

            _winapi.CreateJunction(str(target), str(link))
        else:
            link.symlink_to(target, target_is_directory=True)
        # A network folder, say, is accepted as a target and can't be opened.
        return link if os.path.samefile(link, target) else None
    except OSError:
        return None


def _needs_plain_name(rendered: str) -> bool:
    from nk_core import plain_names  # lazy, as on the rest of the package route

    needed: bool = plain_names.needs_plain_name(rendered)
    return needed


def _plain_name(path: Path) -> Path:
    from nk_core import plain_names  # lazy, as on the rest of the package route

    try:
        named: Path = plain_names.NAMES.name(path)
        return named
    except plain_names.PlainNameError as exc:
        raise PackageRouteError("PACKAGE_UNSUPPORTED_PATH", str(exc)) from exc


def _plain_program(command: str) -> str:
    from nk_core import plain_names  # lazy, as on the rest of the package route

    try:
        named: str = plain_names.program(command)
        return named
    except plain_names.PlainNameError as exc:
        raise PackageRouteError("PACKAGE_UNSUPPORTED_PATH", str(exc)) from exc


def _windows_short_path(path: Path) -> Path | None:
    from nk_core import plain_names  # lazy, as on the rest of the package route

    short: Path | None = plain_names.windows_short_path(path)
    return short


def _readable_name(path: Path) -> Path | None:
    """``path`` as Make can read it: its own name, else its 8.3 name or a junction on Windows."""
    if not _make_unsafe(path.as_posix()):
        return path
    # Do NOT resolve() the result: on Windows that expands 8.3 aliases back to the long,
    # space-containing name. GetShortPathNameW already returns an absolute path.
    named = _plain_name(path) if _needs_plain_name(path.as_posix()) else _windows_short_path(path)
    if named is None or any(ord(c) < 0x20 for c in named.as_posix()) or _make_unsafe(named.as_posix()):
        return None
    return named


def _too_long_for_make(rendered: str) -> bool:
    return os.name == "nt" and len(rendered) + 85 >= 260


#: What a build writes per byte of the game's programs (the C, its objects, the program and its
#: link map), and what it writes for the runtime. A low estimate: it is there to stop a build
#: that can't fit, not one that might.
_WORK_BYTES_PER_INPUT_BYTE = 32
_WORK_RUNTIME_BYTES = 64 * 1024**2


def _work_bytes(game_elf: Path, module_dir: Path | None, modules: list[dict[str, Any]]) -> int:
    paths = [game_elf]
    if module_dir is not None:
        paths += [module_dir / module["name"] for module in modules]
    # A missing input is refused by name later.
    return _WORK_RUNTIME_BYTES + _WORK_BYTES_PER_INPUT_BYTE * sum(
        path.stat().st_size for path in paths if path.is_file())


def _drive(path: Path) -> Path:
    """The root of the drive that holds ``path``: its letter on Windows, or the folder a drive is mounted at."""
    path = Path(os.path.abspath(path))
    while path != path.parent and not os.path.ismount(path):
        path = path.parent
    return path


def _size_text(size: int) -> str:
    mib = size / 1024**2
    return f"{mib / 1024:.1f} GB" if mib >= 1024 else f"{mib:.0f} MB"


def _disk_full(path: Path, needed_bytes: int, free_bytes: int) -> PackageRouteError:
    drive = _drive(path)
    return PackageRouteError(
        "PACKAGE_DISK_FULL",
        f"Building this game needs about {_size_text(needed_bytes)} of free space on "
        f"{drive.drive or drive}, and {_size_text(free_bytes)} is free.",
    )


def _require_room_for_package(build_workspace: Path, destination: Path) -> None:
    """Refuse a finished build that does not fit beside its destination, before it is copied."""
    needed = sum(path.stat().st_size for path in build_workspace.rglob("*") if path.is_file())
    free = shutil.disk_usage(destination.parent).free
    if free < needed:
        raise _disk_full(destination.parent, needed, free)


def _new_work_folder(output_dir: Path, data_root: Path | None, needed_bytes: int) -> Path | None:
    """A new folder to build in, with a path Make can read and room for the build (#5707).

    Beside the player's data folder, so on its drive; else in the temporary folder; else, as the
    last choice, at the root of the drive with the data folder. None when no place can be used.
    The caller removes the folder (``plain_names.WORK_FOLDERS``).
    """
    from nk_core import plain_names  # lazy, as on the rest of the package route

    beside = (data_root or output_dir).parent
    drive = _drive(beside)
    places = [Path(tempfile.gettempdir()), drive]
    if beside != drive:
        places.insert(0, beside)
    # The finished package is copied to the output's drive, wherever it is built.
    free = shutil.disk_usage(output_dir.parent).free
    if free < needed_bytes:
        raise _disk_full(output_dir.parent, needed_bytes, free)
    full: list[tuple[Path, int, int]] = []
    for place in places:
        try:
            named = _readable_name(place)
            # 48: the folder's own name and that of the workspace in it.
            if named is None or _too_long_for_make(named.as_posix() + "x" * 48) or \
                    place.resolve().is_relative_to(ROOT.resolve()):
                continue
            needed = needed_bytes * (2 if _drive(place) == _drive(output_dir) else 1)
            free = shutil.disk_usage(named).free
            if free < needed:
                full.append((place, needed, free))
                continue
            folder: Path = plain_names.WORK_FOLDERS.new(named, data_root)
            return folder
        except (OSError, PackageRouteError):
            continue  # Not there, or not writable.
    if full:
        # The player's card names the data folder's drive, so prefer that one.
        raise _disk_full(*next((row for row in full if _drive(row[0]) == drive), full[0]))
    return None


def _resolve_make_safe_build_root(
    intended_output_dir: Path, *, data_root: Path | None = None, needed_bytes: int = 0
) -> Path:
    """Pick a build root for an output directory whose path Make can't read.

    Priority:
    (a) the environment variable NK_BUILD_ROOT, if set and Make-safe;
    (b) on Windows, the 8.3 short-path form or a junction of the intended build directory's
        existing parent, if it yields a Make-safe path;
    (c) a new folder with a plain path (_new_work_folder), which the caller removes;
    (d) otherwise fail with PACKAGE_UNSUPPORTED_PATH and an actionable message.
    """
    env_root = os.environ.get("NK_BUILD_ROOT")
    if env_root:
        try:
            cand = Path(env_root).resolve()
            cand_rendered = cand.as_posix()
            if not any(ord(c) < 0x20 for c in cand_rendered) and not _make_unsafe(cand_rendered):
                return cand
        except OSError:
            pass

    parent = intended_output_dir.parent
    if not parent.exists():
        parent.mkdir(parents=True, exist_ok=True)
    refused: PackageRouteError | None = None
    try:
        # A plain parent is here because the output's path is too long, or only its last name is unsafe.
        named = _readable_name(parent) if _make_unsafe(parent.as_posix()) else _windows_short_path(parent)
    except PackageRouteError as exc:
        named, refused = None, exc
    if named is not None and not _make_unsafe(named.as_posix()):
        return named

    folder = _new_work_folder(intended_output_dir, data_root, needed_bytes)
    if folder is not None:
        return folder
    if refused is not None:
        raise refused
    where = data_root or intended_output_dir
    spaced = any(char.isspace() for char in intended_output_dir.as_posix())
    raise PackageRouteError(
        "PACKAGE_UNSUPPORTED_PATH",
        f"The build tools can't work in {where.as_posix()!r}, because its path "
        f"{'has a space' if spaced else 'is too long'}, and no other folder could be used. "
        f"Move {'your Nakagawa data' if data_root else 'the output'} to a folder "
        f"{'without spaces in its path' if spaced else 'with a shorter path'}.",
    )


def _replace_package_folder(source: Path, target: Path) -> None:
    from nk_core import package_cache  # lazy, as on the rest of the package route

    try:
        package_cache.replace_folder(source, target)
    except package_cache.FolderInUseError as exc:
        raise PackageRouteError("PACKAGE_FOLDER_LOCKED", str(exc)) from exc


def _promote_package(build_workspace: Path, destination: Path) -> None:
    dest_parent = destination.parent
    dest_parent.mkdir(parents=True, exist_ok=True)
    staging_dir = Path(tempfile.mkdtemp(prefix=f".{destination.name}.staging-", dir=dest_parent))
    backup_dir: Path | None = None
    try:
        shutil.copytree(build_workspace, staging_dir, dirs_exist_ok=True)
        if destination.exists():
            if destination.is_symlink():
                raise PackageRouteError(
                    "PACKAGE_OUTPUT_CONFLICT", "existing package destination is a symlink"
                )
            backup_dir = dest_parent / f".{destination.name}.backup-{time.time_ns()}"
            _replace_package_folder(destination, backup_dir)
        try:
            _replace_package_folder(staging_dir, destination)
        except BaseException:
            if backup_dir is not None and backup_dir.exists() and not destination.exists():
                _replace_package_folder(backup_dir, destination)
            raise
        else:
            if backup_dir is not None and backup_dir.exists():
                shutil.rmtree(backup_dir, ignore_errors=True)
    finally:
        if staging_dir.exists():
            shutil.rmtree(staging_dir, ignore_errors=True)


def _make_safe_shared_root(env: dict[str, str], cleanup: ExitStack, data_root: Path | None = None) -> None:
    """Give an absolute ``BUILD_ROOT`` in ``env`` a name Make can take, found as for the output folder.

    ``cleanup`` removes the work folder that may be made for it. nk_cli names a folder in the
    player's data folder (package_cache.shared_build_root). A planner run without one, or with a
    relative one, keeps the Makefile's own reading.
    """
    from nk_core import plain_names  # lazy, as on the rest of the package route

    shared = Path(env.get("BUILD_ROOT", ""))
    if not shared.is_absolute():
        return
    if _make_unsafe(shared.as_posix()):
        parent = _resolve_make_safe_build_root(shared, data_root=data_root)
        cleanup.callback(plain_names.WORK_FOLDERS.remove, parent)
        shared = parent / shared.name
    env["BUILD_ROOT"] = shared.as_posix()


def _require_file(path: Path, label: str) -> None:
    if not path.is_file():
        raise PackageRouteError("PACKAGE_INPUT_MISSING", f"{label} is not a file")


def _stage_for_make(path: Path, stage_dir: Path, label: str, *, snapshot: bool = False) -> Path:
    """Return a Make-safe path to the same bytes.

    User inputs commonly live under paths with spaces (for example a Windows
    profile directory). The Make recipes cannot quote them, so such an input
    is copied into the untracked package directory instead of being refused.
    Content hashes are unchanged, so the package contract stays deterministic.
    A snapshot also protects inputs used by both the cache key and the build.
    """
    if not snapshot and not _make_unsafe(path.as_posix()):
        return path
    _require_file(path, label)
    name = re.sub(r"[^A-Za-z0-9._-]", "_", path.name) or "input"
    prefix = re.sub(r"[^A-Za-z0-9._-]", "_", label).strip("._-") or "input"
    stage_dir.mkdir(parents=True, exist_ok=True)
    staged = stage_dir / f"{prefix}_{name}"
    shutil.copyfile(path, staged)
    return staged


def _stage_ace_declaration(
    path: Path, stage_dir: Path, label: str, *, read_symbol_map: bool = True
) -> Path:
    path = _absolute_path(path, label, make_safe=False)
    staged = _stage_for_make(path, stage_dir, label, snapshot=True)
    sidecar = path.with_suffix(".symbols.json")
    if read_symbol_map and sidecar.is_file():
        import enhancement_package

        try:
            source = enhancement_package.load_package(staged, reject_duplicate_keys=True)
        except (OSError, ValueError) as exc:
            raise PackageRouteError("PACKAGE_INVALID_ENHANCEMENT", str(exc)) from exc
        if not enhancement_package.is_published_package(source):
            shutil.copyfile(sidecar, staged.with_suffix(".symbols.json"))
    return staged


def _package_game_name(manifest: dict[str, Any], requested: str | None) -> str:
    candidate = requested or manifest.get("game_name")
    if not candidate:
        title_id = manifest["id"].lower()
        candidate = re.sub(r"-v\d+$", "", title_id) or title_id
    if not GAME_NAME_RE.fullmatch(candidate):
        raise PackageRouteError(
            "PACKAGE_INVALID_GAME_NAME",
            "pass --game-name or set a portable game_name in the title manifest",
        )
    return candidate


def _ensure_untracked_output(output_dir: Path) -> None:
    root = ROOT.resolve()
    if output_dir == root or output_dir == root / "build" or root.is_relative_to(output_dir):
        raise PackageRouteError(
            "PACKAGE_OUTPUT_NOT_DEDICATED",
            "output-dir must be a dedicated package directory and must not contain the repository",
        )
    if output_dir.is_relative_to(root):
        relative = output_dir.relative_to(root).as_posix()
        ignored = subprocess.run(
            ["git", "check-ignore", "--quiet", "--", relative],
            cwd=ROOT,
            check=False,
        )
        if ignored.returncode != 0:
            raise PackageRouteError(
                "PACKAGE_OUTPUT_NOT_UNTRACKED",
                "output-dir is inside the repository but is not ignored by Git",
            )


def _ensure_private_identity_output(manifest: dict[str, Any], output_dir: Path) -> None:
    """Keep retail executable/module hashes out of the public checkout."""
    if manifest.get("kind") != "retail":
        return
    repository_root = ROOT.resolve()
    resolved_output = output_dir.resolve(strict=False)
    if resolved_output == repository_root or resolved_output.is_relative_to(repository_root):
        raise PackageRouteError(
            "PACKAGE_PRIVATE_IDENTITY_PATH",
            "retail title identity contains local executable and module hashes; "
            "write packages under the per-user data root",
        )


def _version_identity(executable: str, label: str) -> tuple[str, str]:
    try:
        completed = subprocess.run(
            [executable, "--version"],
            cwd=ROOT,
            check=False,
            capture_output=True,
            text=True,
            errors="replace",
        )
    except OSError as exc:
        raise PackageRouteError("PACKAGE_TOOLCHAIN_MISSING", f"{label}: {exc}") from exc
    output = completed.stdout or completed.stderr
    first_line = next((line.strip() for line in output.splitlines() if line.strip()), "")
    if completed.returncode != 0 or not first_line:
        raise PackageRouteError(
            "PACKAGE_TOOLCHAIN_VERSION_FAILED",
            f"could not identify {label} (exit {completed.returncode})",
        )
    return Path(executable.replace("\\", "/")).name, first_line


def find_make(make_command: str | None = None, path: str | None = None) -> str:
    """The Make program a build runs: `make_command`, or this system's own GNU Make on `path`.

    macOS ships GNU Make 3.81 as `make` and Homebrew installs a current one as `gmake`, so a
    Mac takes `gmake` first and refuses a Make the Makefile would stop on.
    """
    default = "mingw32-make" if os.name == "nt" else "make"
    names = [make_command or default]
    if make_command is None and sys.platform == "darwin":
        names.insert(0, "gmake")
    executable = next((found for name in names if (found := shutil.which(name, path=path))), None)
    hint = "; install Homebrew GNU Make with: brew install make (provides gmake)" if len(names) > 1 else ""
    if executable is None:
        raise PackageRouteError(
            "PACKAGE_TOOLCHAIN_MISSING", f"{names[-1]} is not available on PATH{hint}")
    if len(names) > 1:
        version = re.match(r"GNU Make (\d+)\.\d+", _version_identity(executable, "Make")[1])
        if version and int(version.group(1)) < 4:
            raise PackageRouteError(
                "PACKAGE_TOOLCHAIN_MISSING",
                f"GNU Make 4.0 or newer is required (found {version.group()} at {executable}){hint}")
    return executable


def _selected_guest_modules(
    manifest: dict[str, Any], selected_optional: set[str]
) -> list[dict[str, Any]]:
    return [
        module
        for module in manifest["modules"]
        if module["role"] == "guest-prx"
        or (module["role"] == "optional-guest-prx" and module["name"] in selected_optional)
    ]


def _analysis_base(module: dict[str, Any], path: Path) -> int | None:
    """The base a guest module is analyzed at: its manifest address when fixed; for a
    runtime-placed module its link space -- base 0 for a relocatable PSP module, its
    absolute link addresses for a fixed-address image -- exactly as codegen translates it."""
    if module.get("placement") != "runtime":
        returned: int | None = module["load_address"]
        return returned
    with path.open("rb") as stream:
        header = stream.read(18)
    if len(header) == 18 and header[:4] == b"\x7fELF" and int.from_bytes(header[16:18], "little") == 0xFFA0:
        return 0
    return None


def _imports_no_source_exports(rows: list[dict[str, Any]],
                               sources: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """The import rows no input of this build exports.

    A game splits its code across modules that import each other's libraries by NID. Such
    an import names the game's own code, not a function the runtime has to serve, and a
    game of many modules has thousands of them."""
    import psp_import_table

    exported: set[tuple[str, str]] = set()
    for source in sources:
        try:
            table = psp_import_table.parse_export_table(source["path"].read_bytes())
        except psp_import_table.ImportTableError:
            continue  # code generation names this module's table
        for library in table.user_callable_libraries() if table else ():
            exported.update((library.name, f"0x{nid:08x}") for nid in library.function_nids)
    return [row for row in rows if (row["library"], row["nid"]) not in exported]


#: Most distinct unsupported imports build-report.json lists. A row is about 180 bytes (250
#: with a long import name) and ten structural nodes, so this keeps the member under 2 MB and
#: 82,000 nodes, inside the package reader's 4 MiB and 262,144-node ceilings
#: (package_cache.MAX_BUILD_REPORT_JSON_*) with room for every other member. Distinct imports are bounded by the PSP's NID space,
#: not by the title; the cap is the stated bound, and ``coverage`` counts what it left out.
MAX_REPORT_IMPORT_ROWS = 8192


def _fold_unsupported_imports(
    rows: list[dict[str, Any]],
) -> tuple[list[dict[str, Any]], int]:
    """The bounded ``unsupported.imports`` list of build-report.json, and the distinct count.

    ``_make_input_images`` returns one row per module that imports a function. A game of
    dozens of modules imports the same few thousand NIDs from each, so the row count grows
    with modules times NIDs while the information (which functions the runtime lacks) grows
    with the NIDs alone (#3362: 139,543 rows, 2,427 distinct, 26 MB). The report keeps one
    row per distinct library, NID, name and classification, with ``module_count`` (how many
    modules import it) in place of the per-module ``module`` field, sorted for a
    deterministic report and cut at MAX_REPORT_IMPORT_ROWS. The second value is the distinct
    count before the cut.
    """
    folded: dict[tuple[str, str, str, str], dict[str, Any]] = {}
    modules: dict[tuple[str, str, str, str], set[str]] = {}
    for row in rows:
        key = (row["library"], row["nid"], row["name"] or "", row["classification"])
        if key not in folded:
            folded[key] = {name: value for name, value in row.items() if name != "module"}
            modules[key] = set()
        modules[key].add(row["module"])
    listed = []
    for key in sorted(folded)[:MAX_REPORT_IMPORT_ROWS]:
        listed.append({**folded[key], "module_count": len(modules[key])})
    return listed, len(folded)


#: The calls that open an ad hoc socket or a peer search. A game that imports one can play with
#: others over ad hoc; one that only asks sceNetAdhocctl for the connection's state cannot.
AD_HOC_PLAY_IMPORTS = frozenset({
    "sceNetAdhocMatchingCreate",
    "sceNetAdhocPdpCreate",
    "sceNetAdhocPtpListen",
    "sceNetAdhocPtpOpen",
})


def _make_input_images(
    manifest: dict[str, Any],
    executable_path: Path,
    module_dir: Path | None,
    psp_header: Path | None,
    selected_optional: set[str],
    *,
    cheat_variant: bool = False,
) -> tuple[list[dict[str, Any]], dict[str, Any], list[dict[str, Any]], list[dict[str, str]]]:
    """Validate source ELF inputs and collect deterministic analysis/import counts."""
    try:
        import analyze
        import import_audit
        from hle_manifest import build_manifest as build_hle_manifest
        from imports import ImportTableError, _import_model
        from types import SimpleNamespace

        normalized = title_manifest.validate_manifest(manifest)
        selected_modules = _selected_guest_modules(normalized, selected_optional)
        sources: list[dict[str, Any]] = [{
            "name": "executable",
            "path": executable_path,
            "base": normalized["executable"]["base"],
            "module_name": None,
        }]
        for module in selected_modules:
            if module_dir is None:
                raise PackageRouteError(
                    "PACKAGE_MODULE_DIR_REQUIRED",
                    f"module_dir is required for guest PRX {module['name']}",
                )
            path = module_dir / module["name"]
            _require_file(path, f"guest PRX {module['name']}")
            sources.append({
                "name": module["name"],
                "path": path,
                "base": _analysis_base(module, path),
                "module_name": module["name"],
                "required": module["required"],
            })

        registry = build_hle_manifest()
        analyzed_sources: list[dict[str, Any]] = []
        analysis_summary = {"analyzed_functions": 0, "executable_regions": 0}
        unsupported_imports: list[dict[str, Any]] = []
        ad_hoc_nids: set[str] = set()
        diagnostics: list[dict[str, str]] = []
        extra_spans = [
            (span["start"], span["end"])
            for span in normalized["executable"]["extra_executable_spans"]
        ]
        if psp_header is not None:
            _require_file(psp_header, "PSP header")

        for source in sources:
            base = source["base"]
            try:
                elf = analyze.Elf(str(source["path"]), base=base,
                                  cheat_variant=cheat_variant and source["name"] == "executable")
            except analyze.InvalidCodeOverlayInitTarget as exc:
                # Only runtime-placed code overlays have a codegen refusal descriptor.
                if source["module_name"] is None or base is not None:
                    raise
                name = source["name"]
                reason = f"code overlay cannot be translated: {exc}"
                if source["required"]:
                    raise PackageRouteError("PACKAGE_OVERLAY_REFUSED", f"{name}: {reason}") from exc
                diagnostics.append({"module": name, "message": reason})
                print(f"PACKAGE_OVERLAY_REFUSED: {name}: {reason}", flush=True)
                continue  # The Make plan still passes the overlay to codegen.
            try:
                starts, ranges = analyze.analyze(
                    elf,
                    extra_spans=extra_spans if source["name"] == "executable" else None,
                )
            except ImportTableError as exc:
                raise PackageRouteError(
                    exc.code, f"{source['name']}: {exc}"
                ) from exc
            if ranges == [(0, 0)]:
                raise PackageRouteError(
                    "PACKAGE_NO_EXECUTABLE_REGIONS",
                    f"{source['name']} has no analyzer-owned executable region",
                )
            for finding in elf.envelope_findings:
                diagnostics.append({"module": source["name"], "message": finding})
            source["elf"] = elf
            source["ranges"] = ranges
            source["analyzed_functions"] = len(starts)
            analysis_summary["analyzed_functions"] += len(starts)
            analysis_summary["executable_regions"] += len(ranges)

            try:
                with source["path"].open("rb") as stream:
                    overlay = analyze.is_code_overlay(stream.read(18))
                # A code overlay has no import table: it calls the executable's stubs.
                stubs, findings = ({}, []) if overlay else _import_model(elf)
            except ImportTableError as exc:
                raise PackageRouteError(
                    exc.code, f"{source['name']}: {exc}"
                ) from exc
            except (ValueError, RuntimeError) as exc:
                raise PackageRouteError(
                    "PACKAGE_INVALID_IMPORT_TABLE",
                    f"{source['name']}: {exc}",
                ) from exc
            for finding in findings:
                diagnostics.append({"module": source["name"], "message": str(finding)})
            functions = [
                SimpleNamespace(stub_addr=addr, library=lib, nid=nid)
                for addr, (lib, nid) in sorted(stubs.items())
            ]
            classified = import_audit.classify_imports(
                functions, registry, with_addresses=True, findings=findings
            )
            for row in classified["imports"]:
                if row["name"] in AD_HOC_PLAY_IMPORTS:
                    ad_hoc_nids.add(row["nid"])
                if row["classification"] != "dedicated":
                    unsupported_imports.append({
                        "boundary": f"PSP import {row['lib']}:{row['nid']}",
                        "module": source["name"],
                        "library": row["lib"],
                        "nid": row["nid"],
                        "name": row["name"],
                        "classification": row["classification"],
                        "status": "in the works",
                        "tracking_issue": None,
                    })
            analyzed_sources.append(source)
        unsupported_imports = _imports_no_source_exports(unsupported_imports, analyzed_sources)
        unsupported_imports.sort(
            key=lambda row: (row["module"], row["library"], row["nid"])
        )
        # The player offers Play online for a game whose count is not zero. An ad hoc library
        # among the game's own modules changes nothing: the runtime still serves these calls.
        analysis_summary["ad_hoc_play_import_count"] = len(ad_hoc_nids)
        return analyzed_sources, analysis_summary, unsupported_imports, diagnostics
    except PackageRouteError:
        raise
    except ImportTableError as exc:
        raise PackageRouteError(exc.code, str(exc)) from exc
    except (OSError, ValueError, RuntimeError) as exc:
        raise PackageRouteError("PACKAGE_INVALID_ELF", str(exc)) from exc


#: The lines tools/codegen.py write_unit_opt_makefile writes (#1730). Make reads the file,
#: so nothing else may be in it: a comment, a unit row, or that unit's level.
_UNIT_FALLBACK_ROW = re.compile(r"# unit ([A-Za-z0-9_.-]+) body (\w+) bytes ([1-9][0-9]*)")
_UNIT_FALLBACK_LEVEL = re.compile(r"RECOMP_UNIT_OPT_([A-Za-z0-9_.-]+) := (-O[0-3sg])")


def _read_unit_fallbacks(opt_makefile: Path) -> list[dict[str, Any]]:
    """The units codegen compiles below the build's level (tools/codegen.py
    write_unit_opt_makefile, #1730), one build-report row each.

    Codegen always writes the file, and Make executes it, so a missing file, a line that is
    not a comment, a row or its level, or a row and level that do not pair up is refused
    before Make runs.
    """
    def refuse(detail: str) -> PackageRouteError:
        return PackageRouteError("PACKAGE_INVALID_CODEGEN_REPORT", f"{opt_makefile.name}: {detail}")

    if not opt_makefile.is_file():
        # A missing generated-code output, as _record_aot_stage names one.
        raise PackageRouteError(
            "PACKAGE_BUILD_INCOMPLETE", f"missing generated-code outputs: {opt_makefile.name}")
    try:
        text = opt_makefile.read_text(encoding="ascii")
    except (OSError, UnicodeDecodeError) as exc:
        raise refuse(f"unreadable: {exc}") from exc
    rows: list[dict[str, Any]] = []
    levels: dict[str, str] = {}
    for line in text.splitlines():
        row_match = _UNIT_FALLBACK_ROW.fullmatch(line)
        level_match = _UNIT_FALLBACK_LEVEL.fullmatch(line)
        if row_match:
            rows.append({"unit": row_match.group(1), "body": row_match.group(2), "bytes": int(row_match.group(3))})
        elif level_match:
            if level_match.group(1) in levels:
                raise refuse(f"{level_match.group(1)} has two levels")
            levels[level_match.group(1)] = level_match.group(2)
        elif not line.startswith("# "):
            raise refuse(f"unexpected line {line[:80]!r}")
    units = [row["unit"] for row in rows]
    if len(set(units)) != len(units) or set(units) != set(levels):
        raise refuse("every unit row needs exactly one level line, and every level a row")
    for unit_row in rows:
        unit_row["level"] = levels[unit_row["unit"]]
    return rows


def _read_codegen_fallbacks(
    stub_report: Path, sources: list[dict[str, Any]]
) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    regions: list[dict[str, Any]] = []
    instructions: list[dict[str, Any]] = []
    for line in stub_report.read_text(encoding="ascii").splitlines():
        if not line.strip():
            continue
        address_text, _, reason = line.partition(" ")
        # A runtime-placed module's fallbacks are in its own link space and carry its
        # name: <module>@0x<link address>. Every other line is a primary-image or
        # fixed-module address.
        module_name, at, address_part = address_text.rpartition("@")
        try:
            entry = int(address_part if at else address_text, 16)
        except ValueError as exc:
            raise PackageRouteError(
                "PACKAGE_INVALID_CODEGEN_REPORT", "malformed codegen fallback address"
            ) from exc
        if at:
            owner = next((source for source in sources if source["name"] == module_name), None)
            if owner is None:
                raise PackageRouteError(
                    "PACKAGE_INVALID_CODEGEN_REPORT",
                    "codegen fallback names a module the plan did not select",
                )
        else:
            owner = next(
                (
                    source
                    for source in sources
                    if any(lo <= entry < hi for lo, hi in source["ranges"])
                ),
                None,
            )
        module = owner["name"] if owner is not None else "executable region"
        region = {
            "boundary": f"AOT function at 0x{entry:08x}",
            "module": module,
            "entry_address": f"0x{entry:08x}",
            "reason": reason,
            "status": "in the works",
            "tracking_issue": None,
        }
        regions.append(region)

        location = re.search(r"\bat (0x[0-9a-fA-F]{8})\b", reason)
        if location is None:
            continue
        instruction_address = int(location.group(1), 16)
        instruction_owner = owner if at else next(
            (
                source
                for source in sources
                if any(lo <= instruction_address < hi for lo, hi in source["ranges"])
            ),
            owner,
        )
        word = (
            instruction_owner["elf"].read_at_vaddr(instruction_address, 4)
            if instruction_owner is not None
            else None
        )
        instructions.append({
            "boundary": f"Allegrex instruction at 0x{instruction_address:08x}",
            "module": instruction_owner["name"] if instruction_owner is not None else module,
            "address": f"0x{instruction_address:08x}",
            "word": f"0x{int.from_bytes(word, 'little'):08x}" if word and len(word) == 4 else None,
            "reason": reason,
            "status": "in the works",
            "tracking_issue": None,
        })
    regions.sort(key=lambda row: (row["module"], row["entry_address"]))
    instructions.sort(key=lambda row: (row["module"], row["address"]))
    return regions, instructions


def _required_local_assets(
    manifest: dict[str, Any],
    selected_optional: set[str],
    module_hashes: dict[str, str],
    output_dir: Path,
    target: str = "host",
) -> list[dict[str, Any]]:
    filesystem = manifest["filesystem"]
    assets: list[dict[str, Any]] = []
    if filesystem["data_root"]:
        assets.append({
            "kind": "title-data-root",
            "path": filesystem["data_root"],
            "required": True,
            "provisioning": "local title data supplied by the user",
        })
    contract = manifest.get("runtime_contract")
    if contract and contract["resources"]["mode"] == "manifest-filesystem":
        for locator in contract["resources"]["locators"]:
            assets.append({
                "kind": "runtime-resource-locator",
                "path": locator,
                "required": True,
                "provisioning": "local title data supplied by the user",
            })
    for module in sorted(manifest["modules"], key=lambda item: item["name"]):
        if module["role"] not in {"guest-prx", "optional-guest-prx"}:
            continue
        selected = (
            module["role"] == "guest-prx"
            or module["name"] in selected_optional
        )
        asset: dict[str, Any] = {
            "kind": "guest-prx",
            "name": module["name"],
            "load_address": _module_placement_text(module),
            "required": bool(module["required"]),
            "included_in_aot": selected,
            "provisioning": "local title module supplied by the user",
        }
        if module["name"] in module_hashes:
            asset["sha256"] = module_hashes[module["name"]]
        assets.append(asset)

    # The libraries the built program loads: an Android package's library loads SDL3 and the
    # Vulkan loader as a Linux program does, whatever host built it.
    if os.name == "nt" and target == "host":
        assets.extend((
            {
                "kind": "host-runtime-library",
                "name": "SDL3.dll",
                "required": True,
                "bundled": (output_dir / "SDL3.dll").is_file(),
                "resolution": "package directory",
            },
            {
                # Only a title built with text support needs it (src/core/nk_sdl_startup_win32.c, #6168).
                "kind": "host-runtime-library",
                "name": "SDL3_ttf.dll",
                "required": False,
                "bundled": (output_dir / "SDL3_ttf.dll").is_file(),
                "resolution": "package directory",
            },
            {
                "kind": "host-runtime-library",
                "name": "vulkan-1.dll",
                "required": True,
                "bundled": (output_dir / "vulkan-1.dll").is_file(),
                "resolution": "system Vulkan loader or package directory",
            },
        ))
    else:
        assets.extend((
            {
                "kind": "host-runtime-library",
                "name": "SDL3 shared library",
                "required": True,
                "resolution": "host runtime library search path",
            },
            {
                "kind": "host-runtime-library",
                "name": "Vulkan loader",
                "required": True,
                "resolution": "host runtime library search path",
            },
        ))
    return sorted(assets, key=lambda item: (item["kind"], item.get("name", item.get("path", ""))))


def _hash_package_inputs(
    manifest_path: Path,
    game_elf: Path,
    selected_modules: list[dict[str, Any]],
    module_input_paths: dict[str, Path],
    psp_header: Path | None,
) -> dict[str, Any]:
    module_placements = {module["name"]: _module_placement_text(module) for module in selected_modules}
    return {
        "manifest": {"sha256": _sha256_file(manifest_path)},
        "executable": {"sha256": _sha256_file(game_elf)},
        "modules": [
            {
                "name": name,
                "load_address": module_placements[name],
                "sha256": _sha256_file(path),
            }
            for name, path in sorted(module_input_paths.items())
        ],
        "psp_header": {"sha256": _sha256_file(psp_header)} if psp_header is not None else None,
    }


def _cache_codegen_options(
    plan: dict[str, Any],
    *,
    selected_optional: set[str],
    funcs_per_chunk: int,
    enhancement_package_path: Path | None = None,
    code_hook_package_path: Path | None = None,
    staged_symbol_map: Path | None = None,
) -> dict[str, Any]:
    from nk_core import package_cache

    options = {
        "base": plan["environment"]["GAME_BASE"],
        "entry": plan["environment"]["GAME_ENTRY"],
        "title_extra_spans": plan["environment"]["TITLE_EXTRA_SPANS"],
        "profile": plan["codegen_profile"],
        "funcs_per_chunk": funcs_per_chunk,
        "optional_modules": sorted(selected_optional),
        "codegen_tool": os.environ.get("CODEGEN_TOOL", "tools/codegen.py"),
        "codegen_user_args": os.environ.get("CODEGEN_USER_ARGS", ""),
        "lle_cpu": os.environ.get("LLE_CPU", ""),
        "stale_code_policy": os.environ.get(
            "STALE_CODE_POLICY", os.environ.get("SR_STALE_POLICY", "")
        ),
        # Codegen chunks a package by size unless the caller chose otherwise; the key
        # names the target it really used.
        "chunk_target_bytes": package_cache.package_chunking()["CHUNK_TARGET_BYTES"],
    }
    # Mirrors nk_cli._package_codegen_options: the Makefile adds --nan-trap itself, so the
    # options name it only when it is on, leaving untrapped keys unchanged.
    if package_cache.nan_trap_enabled(os.environ):
        options["nan_trap"] = True
    env_for_enh = dict(os.environ)
    if enhancement_package_path is not None:
        env_for_enh["ENHANCEMENT_PACKAGE"] = str(enhancement_package_path)
    if code_hook_package_path is not None:
        env_for_enh["ENHANCEMENT_CODE_HOOK_PACKAGE"] = str(code_hook_package_path)
    enhancement = package_cache.enhancement_package_options(env_for_enh, staged_symbol_map=staged_symbol_map)
    if "enhancement_explicit_symbol_map" in enhancement:
        options["codegen_user_args"] = package_cache.package_codegen_user_args(env_for_enh)
    options.update(enhancement)
    # Named only for the LLVM IR backend (#330), so C-backend keys are unchanged.
    options.update(package_cache.llvm_backend_options(os.environ, repository_root=ROOT))
    # Named only when the build translates code captures (#4010): the package's cache metadata,
    # build-report.json included, then says how many.
    options.update(package_cache.code_capture_options(options["codegen_user_args"], repository_root=ROOT))
    return options


def _aot_required_outputs(game_name: str) -> set[str]:
    """The generation phase's outputs every reusable AOT source must hold."""
    return {
        f"{game_name}_recomp.c",
        f"{game_name}_recomp_funcs.h",
        f"{game_name}_recomp_stubs.txt",
        f"{game_name}_image.bin",
        f"{game_name}_imports.toml",
        f"{game_name}_recomp_opt.mk",
    }


def _read_static_coverage(path: Path) -> dict[str, Any] | None:
    """The ``total`` of codegen's coverage report (tools/codegen.py write_coverage_report).

    A generation stage from before the report existed has no file; its build report then
    says so with None rather than a guess.
    """
    if not path.is_file():
        return None
    from nk_core import package_cache
    try:
        report = package_cache.read_build_report_json(path)
    except package_cache.BoundedJsonError as exc:
        raise PackageRouteError("PACKAGE_INVALID_CODEGEN_REPORT", f"coverage report: {exc}") from exc
    total = report.get("total") if isinstance(report, dict) else None
    if not isinstance(total, dict):
        raise PackageRouteError("PACKAGE_INVALID_CODEGEN_REPORT", "coverage report has no total")
    return total


def _is_aot_output(name: str, game_name: str) -> bool:
    """Whether ``name`` is generation-phase output: a required output, a C chunk, the LLVM
    IR half of a chunk and the backend's record (``--backend=llvm``, #330), the per-unit
    optimization levels (``<game>_recomp_opt.mk``, #1730), or a system library's own
    translation units (``nk_lib_*.c``, named apart from the game so that another game's
    build compiles the identical files)."""
    return name in _aot_required_outputs(game_name) or (
        name.startswith(f"{game_name}_recomp_")
        and Path(name).suffix.lower() in {".c", ".h", ".ll"}
    ) or name in (f"{game_name}_recomp_coverage.json", f"{game_name}_recomp_llvm.json") or bool(
        SHARED_LIBRARY_SOURCE_RE.fullmatch(name))


def _remove_other_aot_outputs(destination: Path, game_name: str, keep: set[str]) -> None:
    """Remove generated-code files in ``destination`` that a copy did not bring.

    A package can build in its output folder, where an earlier build's chunks or library
    units may remain; Make compiles every one it finds (#1730: a module once written as one
    unit and now as several would define its bodies twice).
    """
    for path in destination.iterdir():
        if path.is_file() and path.name not in keep and _is_aot_output(path.name, game_name):
            path.unlink()


def _copy_reusable_aot(source: Path, destination: Path, game_name: str) -> None:
    if not source.is_dir() or source.is_symlink():
        raise PackageRouteError("PACKAGE_REUSE_INVALID", "reusable AOT source is not a directory")
    destination.mkdir(parents=True, exist_ok=True)
    exact = _aot_required_outputs(game_name)
    copied: set[str] = set()
    for path in source.iterdir():
        if not path.is_file() or path.is_symlink():
            continue
        if _is_aot_output(path.name, game_name):
            shutil.copy2(path, destination / path.name)
            copied.add(path.name)
    missing = sorted(exact - copied)
    if missing:
        raise PackageRouteError(
            "PACKAGE_REUSE_INVALID",
            "reusable AOT source is incomplete: " + ", ".join(missing),
        )
    _remove_other_aot_outputs(destination, game_name, copied)


def _copy_verified_aot_stage(
    stage: Path,
    destination: Path,
    game_name: str,
    artifacts: dict[str, str],
) -> str | None:
    """Copy an accepted stage's generated code, checking every byte against its record.

    Each file is hashed as it is written, so the digest compared is the digest of the
    bytes the build compiles, not of a second read of the stage. Returns None when
    every copy matches its record. Otherwise it removes everything it copied and names
    the first file that did not match, so a stage that changes between its check and
    this copy is refused rather than compiled.
    """
    names = sorted(
        name for name in artifacts if "/" not in name and _is_aot_output(name, game_name)
    )
    destination.mkdir(parents=True, exist_ok=True)
    copied: list[Path] = []
    mismatch: str | None = None
    try:
        for name in names:
            source = stage / name
            target = destination / name
            if source.is_symlink() or not source.is_file():
                mismatch = f"completion artifact is missing: {name}"
                break
            digest = hashlib.sha256()
            copied.append(target)
            with source.open("rb") as reader, target.open("wb") as writer:
                for block in iter(lambda: reader.read(1024 * 1024), b""):
                    digest.update(block)
                    writer.write(block)
            if digest.hexdigest() != artifacts[name]:
                mismatch = f"completion artifact digest mismatch: {name}"
                break
    except OSError as exc:
        mismatch = f"generated-code stage copy failed: {exc}"
    if mismatch is not None:
        for target in copied:
            try:
                target.unlink(missing_ok=True)
            except OSError as exc:
                # Regenerating over a partial copy could compile its bytes, so a copy
                # that cannot be removed stops the build instead.
                raise PackageRouteError(
                    "PACKAGE_REUSE_INVALID",
                    f"a refused generated-code stage copy could not be removed: {exc}",
                ) from exc
    else:
        _remove_other_aot_outputs(destination, game_name, set(names))
    return mismatch


def _accept_aot_stage(
    stage_dir: Path,
    cache_key: PackageCacheKey,
    destination: Path,
    game_name: str,
):
    """Validate a generated-code stage and copy it into ``destination`` when accepted.

    The checks are the native-only reuse checks: a complete completion record whose
    every artifact is intact, and generated-code cache key components equal to this
    build's. A refused stage leaves ``destination`` without any of its files.
    """
    from nk_core import package_cache

    try:
        stage = _absolute_path(stage_dir, "generated-code stage", make_safe=False)
    except PackageRouteError as exc:
        return package_cache.AotStageDecision(
            False, package_cache.AOT_STAGE_RECORD_MISSING, (str(exc),), {}
        )
    decision = package_cache.evaluate_aot_stage(
        stage, cache_key, required_paths=_aot_required_outputs(game_name)
    )
    if not decision.accepted:
        return decision
    mismatch = _copy_verified_aot_stage(
        stage, destination, game_name, dict(decision.artifacts)
    )
    if mismatch is not None:
        return package_cache.AotStageDecision(
            False, package_cache.AOT_STAGE_ARTIFACT_MISMATCH, (mismatch,), {}
        )
    return decision


def _record_aot_stage(
    build_workspace: Path,
    output_dir: Path,
    game_name: str,
    cache_key: PackageCacheKey,
    title_input_identity: dict[str, Any],
) -> dict[str, Any]:
    """Record a finished generation phase as a reusable generated-code stage.

    The record is the package completion manifest: the build's cache key, the title
    input identity, and the SHA-256 of every file in the stage, written last. It is
    checked once here, as a package is checked after its build, so a stage that would
    be refused is never promoted.
    """
    from nk_core import package_cache

    missing = sorted(
        name for name in _aot_required_outputs(game_name)
        if not (build_workspace / name).is_file()
    )
    if missing:
        raise PackageRouteError(
            "PACKAGE_BUILD_INCOMPLETE",
            "missing generated-code outputs: " + ", ".join(missing),
        )
    package_cache.write_completion_manifest(
        build_workspace, cache_key, title_input_identity=title_input_identity
    )
    decision = package_cache.evaluate_aot_stage(
        build_workspace, cache_key, required_paths=_aot_required_outputs(game_name)
    )
    if not decision.accepted:
        raise PackageRouteError(
            "PACKAGE_BUILD_INCOMPLETE",
            f"generated-code stage failed its own check: {decision.code}: {decision.detail}",
        )
    if build_workspace != output_dir:
        _promote_package(build_workspace, output_dir)
    return {
        "format": "nakagawa-aot-stage",
        "game_name": game_name,
        "cache_key": cache_key,
        "artifact_count": len(decision.artifacts),
    }


def _cache_key_for_build(
    *,
    input_hashes: dict[str, Any],
    title_input_identity: dict[str, Any],
    plan: dict[str, Any],
    selected_optional: set[str],
    funcs_per_chunk: int,
    public_safe: bool = True,
    compiler_name: str,
    enhancement_package_path: Path | None = None,
    code_hook_package_path: Path | None = None,
    staged_symbol_map: Path | None = None,
    target: str = "host",
    stock_digest: str | None = None,
) -> tuple[PackageCacheKey, dict[str, Any], dict[str, str]]:
    # Imported lazily: planning (--manager-plan) must not depend on the package cache.
    if TYPE_CHECKING:
        from .nk_core import package_cache
    else:
        from nk_core import package_cache

    options = _cache_codegen_options(
        plan,
        selected_optional=selected_optional,
        funcs_per_chunk=funcs_per_chunk,
        enhancement_package_path=enhancement_package_path,
        code_hook_package_path=code_hook_package_path,
        staged_symbol_map=staged_symbol_map,
    )
    tool_digests = {
        "planner": package_cache.sha256_file(ROOT / "tools" / "title_codegen_plan.py"),
        "analyzer": package_cache.analyzer_sources_sha256(ROOT),
        "codegen": package_cache.sha256_file(ROOT / "tools" / "codegen.py"),
    }
    if stock_digest:
        options["cheat_stock_sha256"] = stock_digest
    options["planner_sha256"] = tool_digests["planner"]
    key = package_cache.build_cache_key(
        input_hashes=input_hashes,
        title_input_identity=title_input_identity,
        codegen_options=options,
        analyzer_sha256=tool_digests["analyzer"],
        codegen_sha256=tool_digests["codegen"],
        compiler=package_cache.compiler_identity(compiler_name, repository_root=ROOT),
        target=package_cache.compiler_target(repository_root=ROOT),
        runtime_source_digest=package_cache.source_tree_digest(ROOT),
        compile_flags=package_cache.native_compile_flags(
            public_safe=public_safe,
            environment={
                **os.environ,
                **package_cache.package_optimization(),
            },
            sdl3_ttf=package_cache.sdl3_ttf_available(target=target),
        ),
        link_flags=os.environ.get("LDFLAGS", ""),
        # An Android title library links the APK's libSDL3.so; the key names it (#3967).
        sdl3_library_sha256=package_cache.android_sdl3_library_sha256(target=target),
    )
    return key, options, tool_digests


def _build_report_text(report: dict[str, Any]) -> str:
    """Serialize a build report, refusing one the package reader would reject.

    The package validator reads build-report.json back through a bounded reader
    whose ceiling is MAX_BUILD_REPORT_JSON_BYTES, so a report larger than that
    has to fail here, while the build inputs are still known, instead of
    surfacing as an opaque PACKAGE_BUILD_INCOMPLETE after the build has run.
    """
    from nk_core import package_cache  # lazy, as on the rest of the package route

    text = canonical_json(report)
    size = len(text.encode("utf-8"))
    if size > package_cache.MAX_BUILD_REPORT_JSON_BYTES:
        raise PackageRouteError(
            "PACKAGE_REPORT_TOO_LARGE",
            f"build-report.json would be {size} bytes, over the "
            f"{package_cache.MAX_BUILD_REPORT_JSON_BYTES}-byte build report limit",
        )
    # The reader also enforces node/member/item ceilings, so the write side must
    # apply the same scan or an over-node report still fails after the build.
    try:
        package_cache.bounded_json_loads(
            text,
            max_depth=package_cache.MAX_CACHE_JSON_DEPTH,
            max_members=package_cache.MAX_BUILD_REPORT_JSON_MEMBERS,
            max_items=package_cache.MAX_BUILD_REPORT_JSON_ITEMS,
            max_nodes=package_cache.MAX_BUILD_REPORT_JSON_NODES,
        )
    except package_cache.BoundedJsonError as exc:
        raise PackageRouteError(
            "PACKAGE_REPORT_TOO_LARGE",
            f"build-report.json would be rejected by the package reader: {exc}",
        ) from exc
    return text


#: The systems a package can be built for (``build_package``'s ``target``).
PACKAGE_TARGETS = ("host", "android")


def _linux_host() -> bool:
    """True when this build runs on Linux (a test seam)."""
    return sys.platform.startswith("linux")


def _refuse_missing_build_libraries(target: str, make_command: str | None = None,
                                    python_command: str = "python") -> None:
    """Stop a Linux package build for this PC that lacks SDL3 or Vulkan development files.

    A game is compiled against both sets of headers and linked with both libraries, so
    without them Make would generate code for minutes and then stop in the compiler. This
    asks first, in the environment Make is about to run in, with the Python it will use
    (`python_command`: a Linux system may have no `python` command) and of the Make about to
    run (`make_command`, as build_package takes it), and names what is missing (#4053). A
    Windows build and an Android export find their own SDL3 and Vulkan and are not asked.

    What could not be checked is said on a line of its own, and the build goes on: it runs
    the same Make, compiler and link line, and names what stops it (#5955).
    """
    if target != "host" or not _linux_host():
        return
    import nk_doctor_checks

    environment = {**os.environ, "PYTHON": _plain_program(python_command)}
    with ExitStack() as cleanup:
        _make_safe_shared_root(environment, cleanup)
        check = nk_doctor_checks.linux_build_library_gaps(environment, make_command=make_command)
    if check.unanswered:
        # On the stream the caller always reads, before Make's own output.
        print(f"BUILD_LIBRARIES_UNCHECKED: {check.unanswered}", flush=True)
    if check.refusal:
        raise PackageRouteError("BUILD_LIBRARIES_MISSING", check.refusal.partition(": ")[2])


def default_package_target() -> str:
    """``android`` when this interpreter runs on Android (CPython reports
    ``sys.platform == "android"`` there), otherwise ``host``."""
    return "android" if sys.platform == "android" else "host"


def package_executable_name(game_name: str, target: str) -> str:
    """The file the compile goal links (Make's TITLE_OUTPUT): an executable for this
    host, or the shared library TitleActivity loads on Android."""
    if target == "android":
        return f"lib{game_name}.so"
    return f"{game_name}{'.exe' if os.name == 'nt' else ''}"


def package_image_name(executable_name: str) -> str:
    """The runtime image's name in a package: ``<executable stem>_image.bin``, the file every
    package reader looks for beside the executable (``validate_package_cache`` in
    tools/nk_core/package_cache.py, ``nk_title_manifest_validate_aot_package`` in
    src/core/nk_title_manifest.c). For the Android library ``lib<game>.so`` that is
    ``lib<game>_image.bin``, not the ``<game>_image.bin`` Make writes."""
    return f"{Path(executable_name).stem}_image.bin"


def _patch_code(path: Path, patch: Path, executable: dict, stage: Path) -> tuple[Path, str]:
    """One private CWCheat entry. Check every guard against the untouched image."""
    import analyze

    def refusal(reason: str) -> PackageRouteError:
        return PackageRouteError("PACKAGE_CHEAT_REFUSED", reason)

    base = executable["base"]
    elf = analyze.Elf(path, base, cheat_variant=True)
    if elf.reloc is not None and base not in (0, 0x08804000):
        raise refusal("relocated code needs the PSP load address or a base of zero")
    digest = hashlib.sha256(elf.data).hexdigest()
    with patch.open("rb") as source:
        text = source.read(64 * 1024 * 1024 + 1)
    if len(text) > 64 * 1024 * 1024:
        raise refusal("patch exceeds 64 MiB")
    if text.count(b"\n") > 262144 or b"\0" in text:
        raise refusal("too many lines or invalid patch text")
    lines = text.decode("utf-8-sig").splitlines()
    if not lines or lines[0] != f"# sha256 {digest}":
        raise refusal("stock executable digest mismatch")
    spans = [(s["start"], s["end"]) for s in executable["extra_executable_spans"]]
    ranges = analyze.exec_ranges(elf, spans)
    data = bytearray(elf.data)
    writes: dict[int, int] = {}
    name = ""
    for number, line in enumerate(lines[1:], 2):
        line = line.strip()
        if not line or line.startswith(("#", "//")):
            continue
        if not name and line.startswith("_C1 "):
            name = line[4:].strip()
            continue
        where = f"{name or 'patch'}, line {number}"
        match = re.fullmatch(r"_L\s+0x([2Cc])([0-9A-Fa-f]{7})\s+0x([0-9A-Fa-f]{8})", line)
        if not name or not match:
            raise refusal(f"{where}: unsupported patch line")
        kind, offset, value = match.groups()
        addr = 0x08800000 + int(offset, 16)
        if addr >= (title_manifest.HD_MODULE_RAM_HI if executable.get("ram_mib") == 76
                    else title_manifest.GUEST_MODULE_RAM_HI):
            raise refusal(f"{where}: outside user memory")
        if not base and elf.reloc is not None:
            addr -= 0x08804000
        if addr % 4 or not any(lo <= addr and addr + 4 <= hi for lo, hi in ranges):
            raise refusal(f"{where}: not an aligned code word")
        offsets = [s["off"] + addr - s["vaddr"] for s in elf.segments if s["type"] == 1
                   and s["vaddr"] <= addr and addr + 4 <= s["vaddr"] + s["filesz"]]
        if len(offsets) != 1:
            raise refusal(f"{where}: code word has no unique file location")
        word = int(value, 16)
        if kind != "2":
            if elf.read_mapped_span(addr, 4) != word.to_bytes(4, "little"):
                raise refusal(f"{where}: stock word mismatch")
        else:
            if addr in writes or (elf.reloc and addr in elf.reloc.relocated):
                raise refusal(f"{where}: repeated or relocated write")
            writes[addr] = word
            data[offsets[0]:offsets[0] + 4] = word.to_bytes(4, "little")
    if not writes or data == elf.data:
        raise refusal("no code change")
    changed = analyze.Elf(data, base)
    for addr, word in writes.items():
        if changed.read_mapped_span(addr, 4) != word.to_bytes(4, "little"):
            raise refusal("patched word changed during loading")
    target = stage / "patched.elf"
    target.write_bytes(data)
    return target, digest


def build_package(
    manifest: dict[str, Any],
    *,
    manifest_path: Path,
    game_elf: Path,
    output_dir: Path,
    cheat_patch: Path | None = None,
    game_name: str | None = None,
    module_dir: Path | None = None,
    psp_header: Path | None = None,
    codegen_profile: str | None = None,
    include_optional_modules: set[str] | None = None,
    funcs_per_chunk: int = 2000,
    python_command: str = "python",
    make_command: str | None = None,
    reuse_aot_from: Path | None = None,
    native_only: bool = False,
    title_input_identity_file: Path | None = None,
    aot_stage: bool = False,
    reuse_aot_stage: Path | None = None,
    enhancement_package_path: Path | None = None,
    enhancement_data_root: Path | None = None,
    target: str = "host",
    code_hook_package_path: Path | None = None,
    check_build_libraries: bool = False,
    data_root: Path | None = None,
) -> dict[str, Any]:
    """Run the canonical two-phase Make build and emit package/report JSON.

    ``target`` is the system the title runs on: ``host`` (this machine) or ``android``,
    which links the title as the shared library ``lib<game>.so`` TitleActivity loads
    (Make's ``NK_TARGET=android``). An Android build needs ``CC`` naming an Android Clang
    and ``ANDROID_SDL3_INCLUDE`` and ``ANDROID_SDL3_LIBDIR`` naming the APK's SDL3.

    ``aot_stage`` runs only the generation phase into an empty ``output_dir`` and
    records it with the package completion discipline (the cache key and the digest
    of every file, written last) instead of building a package. ``reuse_aot_stage``
    names such a stage: the build compiles its generated code when the stage passes
    the native-only reuse checks for this build's cache key, and otherwise generates
    the code again. The decision is printed as one ``AOT_STAGE_REUSE:`` line before
    Make runs.

    ``data_root`` is the player's data folder. A build whose output path Make can't read works
    in a folder beside it, and the folder is noted there (plain_names.WorkFolders).
    """
    from nk_core import package_cache

    step_began = time.perf_counter()
    steps: dict[str, float] = {}

    def step_ended(name: str) -> None:
        nonlocal step_began
        now = time.perf_counter()
        steps[name], step_began = now - step_began, now

    if target not in PACKAGE_TARGETS:
        raise PackageRouteError(
            "PACKAGE_INVALID_TARGET",
            f"target {target!r} is not one of {', '.join(PACKAGE_TARGETS)}",
        )
    # The Makefile reads ENHANCEMENT_PACKAGE and CODEGEN_USER_ARGS from the environment,
    # so an inherited one would enhance an authentic package or override the explicit
    # package. A package build names its package with enhancement_package_path only.
    ambient = package_cache.ambient_enhancement_package(os.environ)
    if ambient is not None:
        raise PackageRouteError(
            "PACKAGE_AMBIENT_ENHANCEMENT",
            f"{package_cache.ambient_package_refusal(ambient)} and pass --enhancement-package instead",
        )
    port = package_cache.ambient_port_sources(os.environ)
    if port is not None:
        raise PackageRouteError(
            "PACKAGE_PORT_SOURCES_UNSUPPORTED",
            f"{port} is set: a package can't hold a port's own code yet. Build the port with Make, or "
            "unset it",
        )
    if code_hook_package_path is not None and enhancement_package_path is None:
        raise PackageRouteError(
            "PACKAGE_INVALID_ENHANCEMENT",
            "a code-hook package is applied beside an enhancement package; on its own it is the "
            "--enhancement-package",
        )
    try:
        normalized = title_manifest.validate_manifest(manifest)
    except ValueError as exc:
        raise PackageRouteError("PACKAGE_INVALID_MANIFEST", str(exc)) from exc

    selected_optional = include_optional_modules or set()
    if native_only and reuse_aot_from is None:
        raise PackageRouteError(
            "PACKAGE_REUSE_INVALID",
            "native-only compilation requires a verified reusable AOT source",
        )
    if aot_stage and (
        reuse_aot_from is not None or native_only or reuse_aot_stage is not None
    ):
        raise PackageRouteError(
            "PACKAGE_REUSE_INVALID",
            "a generated-code stage is generated from source and reuses nothing",
        )
    if reuse_aot_stage is not None and (reuse_aot_from is not None or native_only):
        raise PackageRouteError(
            "PACKAGE_REUSE_INVALID",
            "a generated-code stage and a reusable package are alternative AOT sources",
        )
    from nk_core import plain_names  # lazy, as on the rest of the package route

    try:
        plain_names.use_for_tools()
    except plain_names.PlainNameError as exc:
        raise PackageRouteError("PACKAGE_UNSUPPORTED_PATH", str(exc)) from exc
    if check_build_libraries:
        # After the checks of the request itself, before anything is written, staged,
        # analysed or handed to Make.
        _refuse_missing_build_libraries(target, make_command, python_command)
    selected_name = _package_game_name(normalized, game_name)
    # The output directory is written by the Make recipes, so it must itself be
    # Make-safe. Inputs are staged into it when their own paths are not.
    output_dir = _absolute_path(output_dir, "output-dir", make_safe=False)
    _ensure_private_identity_output(normalized, output_dir)
    _ensure_untracked_output(output_dir)
    if cheat_patch and (enhancement_package_path or title_input_identity_file or reuse_aot_from
                        or reuse_aot_stage or target != "host"):
        raise PackageRouteError("PACKAGE_CHEAT_REFUSED", "use a fresh standalone host build")
    if (aot_stage or cheat_patch) and (output_dir.is_symlink() or (output_dir.exists() and (
        not output_dir.is_dir() or any(output_dir.iterdir())
    ))):
        # Generation never removes a chunk it did not write, so a stage recorded over
        # an earlier one would record that run's leftovers as its own output.
        raise PackageRouteError(
            "PACKAGE_OUTPUT_CONFLICT",
            "a generated-code stage or cheat variant needs an empty dedicated output directory",
        )
    output_rendered = output_dir.as_posix()
    # A parent Make cannot read gets a separate build workspace below.
    if any(char in _MAKE_UNSAFE_PATH_CHARS for char in output_dir.name):
        raise PackageRouteError(
            "PACKAGE_UNSUPPORTED_PATH",
            f"output-dir {output_rendered!r} contains characters the Make recipes cannot "
            "quote; choose a location without them",
        )
    has_spaces = _make_unsafe(output_rendered)
    build_root = output_dir
    if has_spaces or _too_long_for_make(output_rendered):
        build_root = _resolve_make_safe_build_root(
            output_dir,
            data_root=(_absolute_path(data_root, "data root", make_safe=False)
                       if data_root is not None else None),
            needed_bytes=_work_bytes(
                game_elf, module_dir, _selected_guest_modules(normalized, selected_optional)),
        )
        try:
            build_root.mkdir(parents=True, exist_ok=True)
            safe_name = re.sub(r"[^A-Za-z0-9._-]", "_", output_dir.name) or "pkg"
            build_workspace = Path(tempfile.mkdtemp(prefix=f".build-{safe_name}-", dir=build_root))
            _ensure_untracked_output(build_workspace)
        except BaseException:
            plain_names.WORK_FOLDERS.remove(build_root)
            raise
    else:
        build_workspace = output_dir
    # Their own names, taken while they are new: a removal goes neither through a junction above
    # them (plain_names) nor to where a link leads that took their place since.
    own_workspace = os.path.realpath(build_workspace)
    own_ace_stage = ""
    shared_cleanup = ExitStack()

    ace_stage_dir: Path | None = None
    staged_symbol_map: Path | None = None
    user_codegen_args = os.environ.get("CODEGEN_USER_ARGS", "")
    try:
        stage_dir = build_workspace / "staged-inputs"
        manifest_path = _absolute_path(manifest_path, "manifest path", make_safe=False)
        game_elf = _absolute_path(game_elf, "executable ELF path", make_safe=False)
        module_dir = (_absolute_path(module_dir, "module-dir", make_safe=False)
                      if module_dir is not None else None)
        psp_header = (_absolute_path(psp_header, "PSP-header path", make_safe=False)
                      if psp_header is not None else None)
        _require_file(manifest_path, "title manifest")
        _require_file(game_elf, "executable ELF")
        manifest_path = _stage_for_make(manifest_path, stage_dir, "title manifest")
        game_elf = _stage_for_make(game_elf, stage_dir, "executable ELF")
        if psp_header is not None:
            psp_header = _stage_for_make(psp_header, stage_dir, "PSP header")
        stock_digest = None
        if cheat_patch:
            build_workspace.parent.mkdir(parents=True, exist_ok=True)
            ace_stage_dir = Path(tempfile.mkdtemp(prefix=".cheat-", dir=build_workspace.parent))
            own_ace_stage = os.path.realpath(ace_stage_dir)
            try:
                game_elf, stock_digest = _patch_code(
                    game_elf, cheat_patch, normalized["executable"], ace_stage_dir)
            except (OSError, RuntimeError, ValueError) as exc:
                raise PackageRouteError("PACKAGE_CHEAT_REFUSED", str(exc)) from exc
        if enhancement_package_path is not None:
            try:
                explicit_symbol_map = package_cache.explicit_symbol_map_path(os.environ)
            except package_cache.PackageCacheError as exc:
                raise PackageRouteError("PACKAGE_INVALID_ENHANCEMENT", str(exc)) from exc
            # The working package can be reused. Its previous sidecars must not
            # become inputs to this build, and promotion must not copy these inputs.
            build_workspace.parent.mkdir(parents=True, exist_ok=True)
            ace_stage_dir = Path(tempfile.mkdtemp(prefix=".ace-", dir=build_workspace.parent))
            own_ace_stage = os.path.realpath(ace_stage_dir)
            if explicit_symbol_map is not None:
                staged_symbol_map = _stage_for_make(
                    explicit_symbol_map, ace_stage_dir, "explicit symbol map", snapshot=True,
                )
                user_codegen_args = package_cache.package_codegen_user_args(os.environ)
            enhancement_package_path = _stage_ace_declaration(
                enhancement_package_path, ace_stage_dir, "enhancement package",
                read_symbol_map=explicit_symbol_map is None,
            )
            if code_hook_package_path is not None:
                code_hook_package_path = _stage_ace_declaration(
                    code_hook_package_path, ace_stage_dir, "code-hook package",
                    read_symbol_map=explicit_symbol_map is None,
                )
        if module_dir is not None and _make_unsafe(module_dir.as_posix()):
            staged_modules = stage_dir / "modules"
            for module in _selected_guest_modules(normalized, selected_optional):
                if _make_unsafe(module["name"]):
                    raise PackageRouteError(
                        "PACKAGE_UNSUPPORTED_PATH",
                        f"guest PRX name {module['name']!r} is not usable in a Make path",
                    )
                source = module_dir / module["name"]
                _require_file(source, f"guest PRX {module['name']}")
                staged_modules.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source, staged_modules / module["name"])
            module_dir = staged_modules
        if enhancement_data_root is not None and enhancement_package_path is not None:
            # Interpolated into the codegen recipe, where a space would split it.
            enhancement_data_root = _make_safe_directory(
                enhancement_data_root, "enhancement data root", link_dir=ace_stage_dir
            )
        if normalized["executable"]["bss_metadata_source"] == "psp-header" and psp_header is None:
            raise PackageRouteError(
                "PACKAGE_PSP_HEADER_REQUIRED",
                "the manifest requires --psp-header for BSS metadata",
            )

        try:
            plan = build_plan(
                normalized,
                game_name=selected_name,
                game_elf=game_elf,
                build_dir=build_workspace,
                module_dir=module_dir,
                psp_header=psp_header,
                codegen_profile=codegen_profile,
                include_optional_modules=selected_optional,
                funcs_per_chunk=funcs_per_chunk,
                python_command=python_command,
            )
        except (OSError, ValueError) as exc:
            raise PackageRouteError("PACKAGE_INVALID_PLAN", str(exc)) from exc

        selected_modules = _selected_guest_modules(normalized, selected_optional)
        module_input_paths: dict[str, Path] = {}
        for module in selected_modules:
            if module_dir is None:
                raise PackageRouteError(
                    "PACKAGE_MODULE_DIR_REQUIRED",
                    f"module_dir is required for guest PRX {module['name']}",
                )
            # module_dir is already absolute: resolved above, or staged in the
            # build workspace, whose root may be an 8.3 short path that resolving
            # would expand back to the spaced name the staging exists to avoid.
            module_path = _require_make_safe(
                module_dir / module["name"], f"guest PRX {module['name']}"
            )
            _require_file(module_path, f"guest PRX {module['name']}")
            module_input_paths[module["name"]] = module_path
        if psp_header is not None:
            _require_file(psp_header, "PSP header")

        if not aot_stage:
            # The build report's analysis; a generated-code stage writes no report.
            try:
                sources, analysis_summary, unsupported_imports, diagnostics = _make_input_images(
                    normalized,
                    game_elf,
                    module_dir,
                    psp_header,
                    selected_optional,
                    cheat_variant=stock_digest is not None,
                )
            except PackageRouteError:
                raise
            except (OSError, ValueError, RuntimeError) as exc:
                raise PackageRouteError("PACKAGE_INVALID_ELF", str(exc)) from exc

        input_hashes = _hash_package_inputs(
            manifest_path, game_elf, selected_modules, module_input_paths, psp_header
        )
        if title_input_identity_file is not None:
            identity_path = _absolute_path(
                title_input_identity_file, "title input identity path", make_safe=False
            )
            try:
                title_input_identity = package_cache.validate_title_input_identity(
                    json.loads(identity_path.read_text(encoding="utf-8"))
                )
            except (OSError, UnicodeError, json.JSONDecodeError, package_cache.PackageCacheError) as exc:
                raise PackageRouteError(
                    "PACKAGE_INVALID_IDENTITY", f"title input identity is invalid: {exc}"
                ) from exc
        else:
            # A direct planner build has no ISO, so it has no PARAM.SFO, container
            # or DISC_VERSION facts to record; those fields stay null. The consumer
            # route (nk_cli build-package) inspects the ISO and always passes a full
            # identity through --title-input-identity-file, and only that route
            # writes the local record that launch and Doctor compare against.
            disc = normalized.get("disc", {})
            header = input_hashes.get("psp_header")
            title_input_identity = package_cache.build_title_input_identity(
                manifest=normalized,
                executable_name=game_elf.name,
                executable_sha256=input_hashes["executable"]["sha256"],
                modules=input_hashes["modules"],
                psp_header_sha256=header["sha256"] if isinstance(header, dict) else None,
                disc_id=disc.get("id") if isinstance(disc, dict) else None,
                region=disc.get("region") if isinstance(disc, dict) else None,
            )
        if title_input_identity["manifest"]["id"] != normalized["id"]:
            raise PackageRouteError(
                "PACKAGE_INVALID_IDENTITY", "title input identity names a different manifest/profile"
            )
        if title_input_identity["main_executable"]["sha256"] != input_hashes["executable"]["sha256"]:
            raise PackageRouteError(
                "PACKAGE_INVALID_IDENTITY", "title input identity does not match the main executable"
            )
        if {item["name"]: item["sha256"] for item in title_input_identity["modules"]} != {
            item["name"]: item["sha256"] for item in input_hashes["modules"]
        }:
            raise PackageRouteError(
                "PACKAGE_INVALID_IDENTITY", "title input identity does not match the module inputs"
            )
        dest_package_path = output_dir / "package.json"
        dest_report_path = output_dir / "build-report.json"
        if dest_package_path.exists():
            try:
                previous_package = json.loads(dest_package_path.read_text(encoding="utf-8"))
            except (OSError, json.JSONDecodeError) as exc:
                raise PackageRouteError(
                    "PACKAGE_OUTPUT_CONFLICT", "existing package.json is not a valid package"
                ) from exc
            if previous_package.get("inputs") != input_hashes:
                raise PackageRouteError(
                    "PACKAGE_OUTPUT_CONFLICT",
                    "output-dir already contains a package built from different inputs",
                )
            if previous_package.get("title_input_identity") != title_input_identity:
                raise PackageRouteError(
                    "PACKAGE_OUTPUT_CONFLICT",
                    "output-dir already contains a package bound to different title input identity",
                )
        elif dest_report_path.exists():
            raise PackageRouteError(
                "PACKAGE_OUTPUT_CONFLICT",
                "output-dir contains build-report.json without its matching package.json",
            )

        make_root = _plain_name(ROOT)
        make_executable = _plain_program(find_make(make_command))
        default_cc = (
            ("gcc" if shutil.which("gcc") else "clang")
            if target == "host" and sys.platform == "darwin"
            else ("gcc" if target == "host" else "")
        )
        cc_name = os.environ.get("CC", default_cc)
        if not cc_name:
            raise PackageRouteError(
                "PACKAGE_TOOLCHAIN_MISSING",
                "an Android build needs CC naming an Android Clang "
                "(aarch64-linux-android<api>-clang from the NDK, or the APK's own)",
            )
        cc_executable = shutil.which(cc_name)
        if cc_executable is None:
            raise PackageRouteError(
                "PACKAGE_TOOLCHAIN_MISSING", f"CC={cc_name!r} is not available on PATH"
            )
        if target == "android":
            # The title library links the APK's libSDL3.so, which the cache key names.
            try:
                package_cache.android_sdl3_library_sha256(target=target)
            except package_cache.PackageCacheError as exc:
                raise PackageRouteError("PACKAGE_TOOLCHAIN_MISSING", str(exc)) from exc
        make_display_name, make_identity = _version_identity(make_executable, "Make")
        cc_display_name, cc_identity = _version_identity(cc_executable, "C compiler")
        if target == "host" and _linux_host():
            import nk_doctor_checks

            for code, banner in (("TOOL_MAKE", make_identity), ("TOOL_GCC", cc_identity)):
                if gap := nk_doctor_checks.linux_tool_version_gap(code, banner):
                    raise PackageRouteError("PACKAGE_TOOLCHAIN_MISSING", gap)
        try:
            cache_key, cache_options, tool_digests = _cache_key_for_build(
                input_hashes=input_hashes,
                title_input_identity=title_input_identity,
                plan=plan,
                selected_optional=selected_optional,
                funcs_per_chunk=funcs_per_chunk,
                compiler_name=cc_name,
                enhancement_package_path=enhancement_package_path,
                code_hook_package_path=code_hook_package_path,
                staged_symbol_map=staged_symbol_map,
                stock_digest=stock_digest,
                target=target,
            )
        except package_cache.CodeCaptureCacheError as exc:
            raise PackageRouteError("PACKAGE_CODE_CAPTURE_INVALID", str(exc)) from exc
        except package_cache.PackageCacheError as exc:
            raise PackageRouteError("PACKAGE_INVALID_ENHANCEMENT", str(exc)) from exc
        if reuse_aot_from is not None:
            reuse_source = _absolute_path(reuse_aot_from, "reusable AOT source", make_safe=False)
            valid_reuse, reuse_reason = package_cache.validate_package_cache(reuse_source)
            if not valid_reuse:
                raise PackageRouteError("PACKAGE_REUSE_INVALID", reuse_reason)
            previous_key = package_cache.package_cache_key(reuse_source)
            decision = package_cache.compare_cache_keys(previous_key, cache_key)
            if not decision.generated_c_reusable:
                detail = ", ".join(decision.reasons) or "cache key mismatch"
                raise PackageRouteError(
                    "PACKAGE_REUSE_REFUSED",
                    "generated C cannot be reused because " + detail,
                )
            if native_only:
                _copy_reusable_aot(reuse_source, build_workspace, selected_name)
        pregenerated = native_only
        if reuse_aot_stage is not None:
            stage_decision = _accept_aot_stage(
                reuse_aot_stage, cache_key, build_workspace, selected_name
            )
            pregenerated = stage_decision.accepted
            stage_line = "AOT_STAGE_REUSE: " + (
                "ACCEPTED" if stage_decision.accepted else "REFUSED"
            ) + f" {stage_decision.code}"
            if stage_decision.detail:
                stage_line += f": {stage_decision.detail}"
            # Printed before Make runs, on the stream the caller reads Make's output from.
            print(stage_line, flush=True)

        extra_elf_specs = [
            arg.split("=", 1)[1]
            for arg in plan["commands"]["codegen"]
            if arg.startswith("--extra-elf=")
        ]
        link_map = build_workspace / f"{selected_name}.map"
        import enhancement_package
        import nk_powershell
        build_environment = nk_powershell.powershell_env(os.environ)
        _make_safe_shared_root(build_environment, shared_cleanup, data_root)
        codegen_user_args = user_codegen_args
        if stock_digest:
            codegen_user_args = f"{codegen_user_args} --cheat-variant".strip()
        # The AOT cache key already binds this independently verified title input identity.
        if title_input_identity_file is not None:
            disc = title_input_identity["disc"]
            timing_identity = enhancement_package.timing_disc_identity(disc["id"], disc["disc_version"])
            if timing_identity is not None:
                codegen_user_args = f"{codegen_user_args} --record-timing-identity={timing_identity}".strip()
        # The optimization the cache key above names is what Make compiles with.
        build_environment.update(
            package_cache.package_optimization(build_environment)
        )
        # The chunking the cache key above names is what codegen writes.
        build_environment.update(package_cache.package_chunking(build_environment))
        build_environment.update({
            "PYTHON": _plain_program(python_command),
            "GAME_NAME": selected_name,
            "GAME_ELF": game_elf.as_posix(),
            "GAME_BASE": plan["environment"]["GAME_BASE"],
            "GAME_RAM_MIB": plan["environment"].get("GAME_RAM_MIB", "32"),
            "GAME_ENTRY": plan["environment"]["GAME_ENTRY"],
            "GAME_EXTRA_ELFS": " ".join(extra_elf_specs),
            "GAME_PSP_HEADER": psp_header.as_posix() if psp_header is not None else "",
            "TITLE_EXTRA_SPANS": plan["environment"]["TITLE_EXTRA_SPANS"],
            "HST_EXTRA_SPANS": "",
            "TITLE_MANIFEST": manifest_path.as_posix(),
            "BUILD_DIR": build_workspace.as_posix(),
            "FUNCS_PER_CHUNK": str(funcs_per_chunk),
            "CODEGEN_PROFILE_ARG": (
                f"--profile={plan['codegen_profile']}"
                if plan["codegen_profile"] != "none"
                else ""
            ),
            "CODEGEN_USER_ARGS": codegen_user_args,
            "LINK_MAP": link_map.as_posix(),
            "PUBLIC_SAFE": "1",
            "NK_AOT_PREGENERATED": "1" if pregenerated else "0",
            # Set either way, so an inherited NK_TARGET never retargets a host build.
            "NK_TARGET": "" if target == "host" else target,
        })
        if enhancement_package_path is not None:
            build_environment["ENHANCEMENT_PACKAGE"] = enhancement_package_path.as_posix()
            if enhancement_data_root is not None:
                build_environment["ENHANCEMENT_DATA_ROOT"] = enhancement_data_root.as_posix()
            if code_hook_package_path is not None:
                build_environment["ENHANCEMENT_CODE_HOOK_PACKAGE"] = code_hook_package_path.as_posix()
        jobs_plan = _host_package_build_plan(build_environment["CHUNK_TARGET_BYTES"])
        build_jobs = jobs_plan.jobs
        print(f"PACKAGE_BUILD_JOBS: {build_jobs} ({jobs_plan.reason}; "
              f"limit: {jobs_plan.limit})", flush=True)
        progress_text = os.environ.get(COMPILE_PROGRESS_FILE_ENV, "")
        progress_file = Path(progress_text) if progress_text else None
        build_environment.pop(COMPILE_PROGRESS_FILE_ENV, None)
        object_cache = _object_cache_from_environment(
            build_environment, package_cache.OBJECT_CACHE_DIR_ENV
        )
        library_cache = _object_cache_from_environment(
            build_environment, package_cache.SHARED_LIBRARY_CACHE_DIR_ENV
        )
        make_overrides: tuple[str, ...] = ()
        if stock_digest:
            make_overrides = (f"CODEGEN_USER_ARGS={codegen_user_args}", f"GAME_ELF={game_elf.as_posix()}")
        if staged_symbol_map is not None:
            snapshot = staged_symbol_map.as_posix()
            # Use the final argument string after the package has added its own options.
            # The final codegen option and Make's prerequisite name the same snapshot.
            codegen_args = f"{build_environment['CODEGEN_USER_ARGS']} --symbol-map={snapshot}".strip()
            build_environment["CODEGEN_USER_ARGS"] = codegen_args
            build_environment["SYMBOL_MAP"] = snapshot
            make_overrides = (f"SYMBOL_MAP={snapshot}", f"CODEGEN_USER_ARGS={codegen_args}")
        if build_workspace != output_dir and _needs_plain_name(Path(own_workspace).as_posix()):
            # GCC writes a source's real path into its dependency file where that is the shorter
            # one, as with a user folder called Łukasz, and Make then finds no rule for a name it
            # can't read (#5618). This workspace is new, so no later Make run reads such a file.
            make_overrides += ("DEPFLAGS=",)
        fonts_made = "no fonts made"
        make_ends_ns: list[int] = []
        step_ended("analysis")
        for make_target in _make_build_targets(native_only=pregenerated, aot_stage=aot_stage):
            make_began_ns = time.time_ns()
            jobs = build_jobs
            job_plan = jobs_plan
            if make_target == "compile":
                # Make executes the per-unit levels: refuse content codegen did not write. A
                # missing file runs nothing, and is refused with the other missing outputs.
                opt_makefile = build_workspace / f"{selected_name}_recomp_opt.mk"
                if opt_makefile.is_file():
                    _read_unit_fallbacks(opt_makefile)
                # The units exist now: one larger than the chunk target needs its own budget.
                largest = _largest_generated_unit(build_workspace, selected_name)
                job_plan = _host_package_build_plan(
                    build_environment["CHUNK_TARGET_BYTES"], largest)
                jobs = job_plan.jobs
                if jobs != build_jobs or job_plan.memory_short:
                    print(f"PACKAGE_BUILD_JOBS: {jobs} for compile, largest unit {largest} bytes "
                          f"({job_plan.reason}; limit: {job_plan.limit})", flush=True)
            command = _make_build_command(
                make_executable, make_target, jobs=jobs, make_overrides=make_overrides,
            )
            try:
                if make_target == "compile" and (progress_file is not None or object_cache is not None):
                    returncode = _run_compile_phase(
                        make_executable,
                        env=build_environment,
                        jobs=jobs,
                        progress_file=progress_file,
                        object_cache=object_cache,
                        library_cache=library_cache,
                        build_dir=build_workspace.as_posix(),
                        plan=job_plan,
                        make_overrides=make_overrides,
                        cwd=make_root,
                        make_ended=lambda: make_ends_ns.append(time.time_ns()),
                    )
                else:
                    returncode = subprocess.run(
                        command, cwd=make_root, env=build_environment, check=False
                    ).returncode
            except OSError as exc:
                raise PackageRouteError("PACKAGE_BUILD_FAILED", str(exc)) from exc
            if returncode != 0:
                raise PackageRouteError(
                    "PACKAGE_BUILD_FAILED", f"{make_display_name} exited with status {returncode}"
                )
            step_ended("translation" if make_target == "pipeline" else make_target)
            if make_target == "compile":
                phase_ended_ns = time.time_ns()
                make_ended_ns = make_ends_ns[0] if make_ends_ns else phase_ended_ns
                parts, fonts_made = _compile_steps(
                    build_workspace, build_workspace / package_executable_name(selected_name, target),
                    make_root / build_environment.get("BUILD_ROOT", "build") / "project-font",
                    make_began_ns, make_ended_ns)
                steps.update(parts)
                if object_cache is not None:
                    steps["storing objects"] = max(0, phase_ended_ns - make_ended_ns) / 1e9

        current_input_hashes = _hash_package_inputs(
            manifest_path, game_elf, selected_modules, module_input_paths, psp_header
        )
        if current_input_hashes != input_hashes:
            raise PackageRouteError(
                "PACKAGE_INPUT_CHANGED",
                "a package input changed while the build was running; rerun with a stable input set",
            )
        if aot_stage:
            return _record_aot_stage(
                build_workspace,
                output_dir,
                selected_name,
                cache_key,
                title_input_identity,
            )

        executable_name = package_executable_name(selected_name, target)
        compiled_executable = build_workspace / executable_name
        image_path = build_workspace / f"{selected_name}_image.bin"
        funcs_header = build_workspace / f"{selected_name}_recomp_funcs.h"
        stub_report = build_workspace / f"{selected_name}_recomp_stubs.txt"
        required_outputs = (compiled_executable, image_path, funcs_header, stub_report, link_map)
        missing_outputs = [path.name for path in required_outputs if not path.is_file()]
        if missing_outputs:
            raise PackageRouteError(
                "PACKAGE_BUILD_INCOMPLETE", "missing build outputs: " + ", ".join(missing_outputs)
            )
        packaged_image = build_workspace / package_image_name(executable_name)
        if packaged_image != image_path:
            # An Android package: its readers find the image as lib<game>_image.bin.
            os.replace(image_path, packaged_image)

        entry_symbols = re.findall(
            r"(?m)^\s*void\s+([fr])_[0-9a-fA-F]+\s*\(",
            funcs_header.read_text(encoding="ascii"),
        )
        aot_callables = sum(1 for prefix in entry_symbols if prefix == "f")
        aot_resumes = sum(1 for prefix in entry_symbols if prefix == "r")
        unsupported_regions, unsupported_instructions = _read_codegen_fallbacks(stub_report, sources)
        # Runtime package schema 3 carries no compiler objects. The package
        # completion manifest still hashes every file that remains in the
        # package; the player's separate object cache owns rebuild reuse. The
        # build report still records every object this build compiled, as the
        # evidence that AOT code was generated and linked.
        generated_objects: list[dict[str, str]] = []
        compiled_objects = [
            {
                "path": path.relative_to(build_workspace).as_posix(),
                "sha256": _sha256_file(path),
            }
            for path in sorted(
                (path for path in build_workspace.rglob("*.o") if path.is_file()),
                key=lambda path: path.relative_to(build_workspace).as_posix(),
            )
        ]
        executable_sha256 = _sha256_file(compiled_executable)
        module_hashes = {row["name"]: row["sha256"] for row in input_hashes["modules"]}
        required_assets = _required_local_assets(
            normalized, selected_optional, module_hashes, build_workspace, target
        )
        runtime_header_hash = _sha256_file(ROOT / "src" / "rt" / "recomp.h")
        tools = {
            "python": platform.python_version(),
            "planner": {"sha256": tool_digests["planner"]},
            "analyzer": {"sha256": tool_digests["analyzer"]},
            "codegen": {"sha256": tool_digests["codegen"]},
            "make": {"command": make_display_name, "identity": make_identity},
            "compiler": {"command": cc_display_name, "identity": cc_identity},
        }
        # One row per distinct import, not per importing module (#3362).
        report_imports, distinct_imports = _fold_unsupported_imports(unsupported_imports)
        unsupported = {
            "imports": report_imports,
            "instructions": unsupported_instructions,
            "regions": unsupported_regions,
        }
        # The level Make compiled the generated code with (a caller's RECOMP_FLAGS override
        # RECOMP_OPT), and each unit codegen gave a lower one because it holds a single
        # oversized body (#1730).
        optimization = {
            "recomp_opt": package_cache.effective_recomp_opt(build_environment),
            "fallback_units": _read_unit_fallbacks(
                build_workspace / f"{selected_name}_recomp_opt.mk"),
        }
        coverage = {
            **analysis_summary,
            "aot_entries": len(entry_symbols),
            "aot_callable_entries": aot_callables,
            "aot_resume_entries": aot_resumes,
            "fallback_entries": len(unsupported_regions),
            "unsupported_import_count": len(unsupported_imports),
            "unsupported_import_distinct_count": distinct_imports,
            "unsupported_import_rows_omitted": distinct_imports - len(report_imports),
            "unsupported_instruction_count": len(unsupported_instructions),
            "unsupported_region_count": len(unsupported_regions),
            "static": _read_static_coverage(build_workspace / f"{selected_name}_recomp_coverage.json"),
        }
        cache = package_cache.cache_metadata(cache_key, cache_options)
        backends_mode = "public"
        backend_limits = [
            "fonts: import your own PSP fonts; the public PGF reader is available for supported inputs",
        ]
        from make_app_icon import read_version
        from package_notices import runtime_source_commit
        # The runtime source commit as the install record (or the checkout) records
        # it; a problem report names it beside the player commit (#2875).
        runtime_source = runtime_source_commit(ROOT)
        report = {
            "format": BUILD_REPORT_FORMAT,
            "schema_version": BUILD_REPORT_SCHEMA_VERSION,
            "title_id": normalized["id"],
            "runtime_abi": {"name": "CpuState", "version": codegen_abi_version()},
            "runtime_source": runtime_source,
            "cache": cache,
            "backends": backends_mode,
            "limits": backend_limits,
            "input_hashes": input_hashes,
            "tools": tools,
            "coverage": coverage,
            "unsupported": unsupported,
            "optimization": optimization,
            "analysis_diagnostics": sorted(
                diagnostics, key=lambda row: (row["module"], row["message"])
            ),
            "artifacts": {
                "executable": executable_name,
                "link_map": link_map.name,
                # Compiled and linked, not kept in the package (schema 3).
                "compiled_objects": compiled_objects,
            },
        }
        package = {
            "format": PACKAGE_FORMAT,
            "schema_version": PACKAGE_SCHEMA_VERSION,
            "cache": cache,
            "title": {
                "id": normalized["id"],
                "display_name": normalized["display_name"],
                "kind": normalized["kind"],
                "manifest_sha256": input_hashes["manifest"]["sha256"],
                "protected_digest": compute_protected_digest(normalized),
            },
            "inputs": input_hashes,
            "title_input_identity": title_input_identity,
            "runtime": {
                "abi": "CpuState",
                "abi_version": codegen_abi_version(),
                "abi_header_sha256": runtime_header_hash,
                "run_entry": _hex(_resolve_run_entry(normalized)),
                "runtime_contract": normalized.get("runtime_contract"),
                "runtime_bindings": normalized.get("runtime_bindings", {}),
                "required_runtime_bindings": normalized.get("required_runtime_bindings", []),
                "source_commit": runtime_source,
                "version": read_version(),
                "build_date": time.strftime("%Y%m%d", time.gmtime(
                    int(os.environ.get("SOURCE_DATE_EPOCH") or time.time()))),
            },
            "executable": {
                "path": executable_name,
                "sha256": executable_sha256,
                "guest_entry": _hex(normalized["executable"]["entry"]),
            },
            "generated_objects": generated_objects,
            "required_local_assets": required_assets,
            "build_report": "build-report.json",
        }
        build_workspace.mkdir(parents=True, exist_ok=True)
        from package_notices import generate_package_notices
        # Notices live beside package.json (THIRD_PARTY_NOTICES/, RELINK.md); the local input
        # identity is package metadata and remains in the user's data root.
        # The linked title (an executable, or Android's lib<title>.so) is the build's own
        # output, not a third-party library.
        generate_package_notices(build_workspace, repo_root=ROOT, project_outputs=(executable_name,),
                                 local_build=True)
        report_path = build_workspace / "build-report.json"
        package_path = build_workspace / "package.json"
        report_path.write_text(_build_report_text(report), encoding="utf-8", newline="\n")
        package_path.write_text(canonical_json(package), encoding="utf-8", newline="\n")
        package_cache.write_completion_manifest(
            build_workspace,
            cache_key,
            title_input_identity=title_input_identity,
            backends=backends_mode,
            limits=backend_limits,
        )
        valid_package, package_reason = package_cache.validate_package_cache(
            build_workspace,
            expected_key=cache_key,
        )
        if not valid_package:
            raise PackageRouteError("PACKAGE_BUILD_INCOMPLETE", package_reason)
        if build_workspace != output_dir:
            _require_room_for_package(build_workspace, output_dir)
            _promote_package(build_workspace, output_dir)
        step_ended("checking")
        print(_build_times_line(steps, fonts_made, job_plan), flush=True)
        return package
    finally:
        shared_cleanup.close()
        if own_ace_stage:
            shutil.rmtree(own_ace_stage, ignore_errors=True)
        if build_workspace != output_dir:
            shutil.rmtree(own_workspace, ignore_errors=True)
            plain_names.WORK_FOLDERS.remove(build_root)


def codegen_abi_version() -> int:
    """Return the version embedded in generated code and checked by recomp.h."""
    import codegen

    return int(codegen.CPU_STATE_ABI_VERSION)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--game-name")
    parser.add_argument("--game-elf", type=Path)
    parser.add_argument("--cheat-patch", type=Path, help="private CWCheat code patch for --package")
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--package", action="store_true", help="build and describe a runnable AOT package")
    parser.add_argument("--output-dir", type=Path, help="dedicated untracked package/build directory")
    parser.add_argument("--module-dir", type=Path)
    parser.add_argument("--psp-header", type=Path)
    parser.add_argument("--title-input-identity-file", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--make-command", help="Make executable (default: mingw32-make on Windows, "
                        "gmake then make on macOS, make elsewhere)")
    parser.add_argument(
        "--target", choices=PACKAGE_TARGETS, default=None,
        help="system the package runs on: host, or android for the shared library "
             "TitleActivity loads (default: android on Android, else host)",
    )
    parser.add_argument("--public-safe", action="store_true", help="accepted for compatibility: packages always build with the public runtime backends")
    parser.add_argument("--reuse-aot-from", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--native-only", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--data-root", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--aot-stage", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--reuse-aot-stage", type=Path, help=argparse.SUPPRESS)
    parser.add_argument(
        "--check-build-libraries", action="store_true",
        help="on Linux, for a host package: stop with BUILD_LIBRARIES_MISSING before anything "
             "is generated or compiled when SDL3's or Vulkan's development files are missing",
    )
    parser.add_argument(
        "--enhancement-package",
        type=Path,
        default=None,
        help="optional declarative enhancement package (e.g. experimental 60 Hz logic rescale)",
    )
    parser.add_argument(
        "--enhancement-data-root",
        type=Path,
        default=None,
        help="the title's extracted files, where the enhancement package's data_files are read",
    )
    parser.add_argument(
        "--code-hook-package",
        type=Path,
        default=None,
        help="a guest_memory_code_hook package applied beside --enhancement-package",
    )
    parser.add_argument(
        "--profile",
        dest="codegen_profile",
        choices=("none", "hst"),
    )
    parser.add_argument(
        "--manager-plan",
        action="store_true",
        help="emit the bounded manager/build configuration instead of command vectors",
    )
    parser.add_argument(
        "--print-protected-digest",
        action="store_true",
        help="print the manifest's protected-semantics digest and exit (no plan is emitted)",
    )
    parser.add_argument("--include-optional-module", action="append", default=[])
    parser.add_argument("--funcs-per-chunk", type=int, default=2000)
    parser.add_argument("--python-command", default="python")
    args = parser.parse_args(argv)
    if args.cheat_patch and not args.package:
        parser.error("--cheat-patch requires --package")
    try:
        manifest = title_manifest.load_manifest(args.manifest)
    except (OSError, ValueError) as exc:
        prefix = "PACKAGE_INVALID_MANIFEST" if args.package else "ERROR"
        print(f"{prefix}: {exc}", file=sys.stderr)
        return 2
    try:
        if args.package:
            if args.print_protected_digest or args.manager_plan:
                parser.error("--package cannot be combined with --print-protected-digest or --manager-plan")
            if args.build_dir is not None:
                parser.error("use --output-dir with --package; --build-dir is for plan output")
            missing = [
                flag
                for flag, value in (("--game-elf", args.game_elf), ("--output-dir", args.output_dir))
                if not value
            ]
            if missing:
                parser.error(f"--package requires {', '.join(missing)}")
            build_package(
                manifest,
                cheat_patch=args.cheat_patch,
                manifest_path=args.manifest,
                game_elf=args.game_elf,
                output_dir=args.output_dir,
                game_name=args.game_name,
                module_dir=args.module_dir,
                psp_header=args.psp_header,
                codegen_profile=args.codegen_profile,
                include_optional_modules=set(args.include_optional_module),
                funcs_per_chunk=args.funcs_per_chunk,
                python_command=args.python_command,
                make_command=args.make_command,
                reuse_aot_from=args.reuse_aot_from,
                native_only=args.native_only,
                title_input_identity_file=args.title_input_identity_file,
                aot_stage=args.aot_stage,
                reuse_aot_stage=args.reuse_aot_stage,
                enhancement_package_path=args.enhancement_package,
                enhancement_data_root=args.enhancement_data_root,
                code_hook_package_path=args.code_hook_package,
                target=args.target or default_package_target(),
                check_build_libraries=args.check_build_libraries,
                data_root=args.data_root,
            )
            return 0
        if (args.output_dir is not None or args.make_command is not None or args.public_safe
                or args.target is not None):
            parser.error("--output-dir, --make-command, --target and --public-safe require --package")
        if args.aot_stage or args.reuse_aot_stage is not None:
            parser.error("--aot-stage and --reuse-aot-stage require --package")
        if args.check_build_libraries:
            parser.error("--check-build-libraries requires --package")
        if args.print_protected_digest:
            print(compute_protected_digest(manifest))
            return 0
        missing = [
            flag
            for flag, value in (
                ("--game-name", args.game_name),
                ("--game-elf", args.game_elf),
                ("--build-dir", args.build_dir),
            )
            if not value
        ]
        if missing:
            parser.error(f"the following arguments are required: {', '.join(missing)}")
        plan_builder = build_manager_plan if args.manager_plan else build_plan
        plan = plan_builder(
            manifest,
            game_name=args.game_name,
            game_elf=args.game_elf,
            build_dir=args.build_dir,
            module_dir=args.module_dir,
            psp_header=args.psp_header,
            codegen_profile=args.codegen_profile,
            include_optional_modules=set(args.include_optional_module),
            funcs_per_chunk=args.funcs_per_chunk,
            python_command=args.python_command,
        )
        print(canonical_json(plan), end="")
        return 0
    except (OSError, ValueError) as exc:
        prefix = "PACKAGE_ROUTE_FAILED" if args.package else "ERROR"
        print(f"{prefix}: {exc}", file=sys.stderr)
        return 2
    except PackageRouteError as exc:
        print(f"{exc.code}: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
