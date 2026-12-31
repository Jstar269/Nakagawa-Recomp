#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from __future__ import annotations

import argparse
from collections.abc import Callable
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import statistics
import subprocess
import sys
import time
from typing import Any

if sys.platform != "win32":
    import resource

try:
    from perf_summary_diff import load_summary
except ModuleNotFoundError:
    from tools.perf_summary_diff import load_summary

ROOT = Path(__file__).resolve().parent.parent
WORKLOADS = (
    ("production-smoke-gap", ("production-smoke-gap",)),
    ("cosim", ("cosim-selftest",)),
    ("psmf-media", ("psmf-media-selftest",)),
    ("audio", ("audio-selftest",)),
    ("audio-resampler", ("audio-resampler-bench",)),
    ("atrac3p", ("atrac3p-bridge-selftest",)),
    ("platform-ladder-gap", ("platform-ladder-gap",)),
    ("platform-ladder-sched", ("platform-ladder-sched",)),
    ("platform-ladder-fs", ("platform-ladder-fs",)),
)
# The platform ladder deletes every ambient SR_* variable before it starts its child (the "SR_*
# namespace rule" in tests/fixtures/platform_ladder/generate.py), so SR_PERF never reaches those runs and
# no summary can exist. They are timed only; a missing summary there is the contract, not a failure.
TIMING_ONLY = frozenset({"platform-ladder-gap", "platform-ladder-sched", "platform-ladder-fs"})
TIMING_ONLY_NOTE = ("timed only: the platform ladder clears SR_* (tests/fixtures/platform_ladder/generate.py, "
                    "SR_* namespace rule), so it writes no SR_PERF summary")


def _make_name(value: str) -> str:
    return shutil.which(value) or value


def _clear_outputs(output_dir: Path) -> None:
    for name in ("perf.json", "perf.csv"):
        (output_dir / name).unlink(missing_ok=True)


def _perf_environment(output_dir: Path, enabled: bool, base: dict[str, str] | None = None) -> dict[str, str]:
    """The process environment that points the runtime's perf output at ``output_dir``."""
    env = os.environ.copy() if base is None else base.copy()
    env["SR_PERF"] = "1" if enabled else "0"
    env["SR_PERF_JSON"] = str((output_dir / "perf.json").resolve())
    env["SR_PERF_CSV"] = str((output_dir / "perf.csv").resolve())
    return env


def _status_from_returncode(returncode: int) -> str:
    """PASS on 0, SKIP on 77 (the make target declined to run), FAIL otherwise."""
    return "PASS" if returncode == 0 else "SKIP" if returncode == 77 else "FAIL"


def _run_one(make: str, python: str, name: str, targets: tuple[str, ...],
             output_root: Path, enabled: bool, build_prefix: str,
             build_root: str | None = None,
             make_assignments: tuple[str, ...] = ()) -> dict[str, Any]:
    output_dir = output_root / name
    output_dir.mkdir(parents=True, exist_ok=True)
    _clear_outputs(output_dir)
    env = _perf_environment(output_dir, enabled)
    env["PYTHON"] = python
    # Targets such as production-smoke-gap, cosim-selftest and the platform ladder place
    # their output under BUILD_ROOT, not BUILD_DIR, so the prefix is the build root too:
    # otherwise two compilers' runs share and reuse those trees, and the overhead runs
    # look for a build the make target never wrote.
    command = [make, *make_assignments, f"BUILD_DIR={build_prefix}/{name}"]
    if build_root is not None:
        command.append(f"BUILD_ROOT={build_root}")
    elif not any(assignment.startswith("BUILD_ROOT=") for assignment in make_assignments):
        command.append(f"BUILD_ROOT={build_prefix}")
    command.extend(targets)
    started = time.perf_counter()
    completed = subprocess.run(command, cwd=ROOT, env=env, check=False,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               text=True, encoding="utf-8", errors="replace")
    duration = time.perf_counter() - started
    summary_path = output_dir / "perf.json"
    output = completed.stdout[-4000:]
    status = _status_from_returncode(completed.returncode)
    if enabled and completed.returncode == 0 and not summary_path.exists() and name not in TIMING_ONLY:
        status = "FAIL"
        output += "\nSR_PERF summary was not produced"
    try:
        summary = str(summary_path.relative_to(ROOT)) if summary_path.exists() else None
    except ValueError:
        summary = str(summary_path) if summary_path.exists() else None
    return {
        "name": name,
        "targets": list(targets),
        "status": status,
        "returncode": completed.returncode,
        "duration_s": duration,
        "summary": summary,
        **({"note": TIMING_ONLY_NOTE} if name in TIMING_ONLY else {}),
        "output": output,
    }


def _timed_child(command: list[str], *, cwd: Path, env: dict[str, str],
                 timeout: int | None = None) -> tuple[subprocess.CompletedProcess[str], float, float | None]:
    if sys.platform != "win32":
        before = resource.getrusage(resource.RUSAGE_CHILDREN)
    start = time.perf_counter()
    with subprocess.Popen(command, cwd=cwd, env=env, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
        try:
            out, err = child.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            child.kill()
            child.communicate()
            raise
        wall = time.perf_counter() - start
        if sys.platform == "win32":
            from perf_attribution import _process_cpu
            cpu = _process_cpu(child)
        else:
            after = resource.getrusage(resource.RUSAGE_CHILDREN)
            cpu = (after.ru_utime - before.ru_utime) + (after.ru_stime - before.ru_stime)
        return subprocess.CompletedProcess(command, child.returncode, out, err), wall, cpu


def _runtime_sample(name: str, build: Path, directory: Path) -> dict[str, Any]:
    """Time only the native children. The fixture drivers still own their checks and environment."""
    wall = 0.0
    cpu: float | None = 0.0
    counts: list[dict[str, int | None]] = []

    def measure(command: list[str], *, env: dict[str, str], cwd: Path = ROOT,
                timeout: int | None = None, **_kwargs: Any) -> subprocess.CompletedProcess[str]:
        nonlocal wall, cpu
        if name not in TIMING_ONLY:
            folder = directory / str(len(counts))
            folder.mkdir(parents=True, exist_ok=True)
            _clear_outputs(folder)
            env = _perf_environment(folder, True, env)
        done, elapsed, used = _timed_child(command, cwd=cwd, env=env, timeout=timeout)
        if done.returncode:
            raise RuntimeError(f"{name} exited {done.returncode}\n{done.stdout}{done.stderr}")
        wall += elapsed
        cpu = None if cpu is None or used is None else cpu + used
        if name not in TIMING_ONLY:
            guest = load_summary(folder / "perf.json")["guest"]
            counts.append({key: guest[key] for key in ("aot_instruction_count", "interpreter_instructions")})
        return done

    result = _workload_output(name, build, measure)

    def total(key: str) -> int | None:
        values = [row[key] for row in counts]
        return None if not values or None in values else sum(v for v in values if v is not None)

    return {"wall_s": wall, "cpu_s": cpu, "result_sha256": hashlib.sha256(result.encode()).hexdigest(),
            "aot_instruction_count": total("aot_instruction_count"),
            "interpreter_instructions": total("interpreter_instructions")}


def _workload_output(name: str, build: Path, run_child: Callable[..., subprocess.CompletedProcess[str]]) -> str:
    """Repeat the run part of the Make recipe. The two Python drivers print the checked guest result."""
    output = io.StringIO()
    if name in TIMING_ONLY or name == "production-smoke-gap":
        ladder = name in TIMING_ONLY
        fixture = "platform_ladder" if ladder else "production_smoke"
        run = runpy.run_path(str(ROOT / "tests" / "fixtures" / fixture / "generate.py"))["run"]
        mode = name.removeprefix("platform-") if ladder else "aot-gap"
        with contextlib.redirect_stdout(output):
            if run(build / "platform-ladder" / mode if ladder else build / name, mode, run_child=run_child):
                raise RuntimeError(f"{name} driver failed")
    else:
        suffix = ".exe" if os.name == "nt" else ""
        exe = {"audio": "audio_selftest" + suffix, "audio-resampler": "audio_resampler_bench" + suffix,
               "atrac3p": "atrac3p_bridge_selftest.exe", "cosim": "cosim_selftest.exe",
               "psmf-media": "psmf_media_selftest.exe"}[name]
        args: list[list[str]] = [[]]
        if name == "cosim":
            args = [[str(build / name / "cosim_image.bin"), "0x08900000", str(build / name / "fixture/traces")]]
        if name == "psmf-media":
            args = [["--fuzz-iters", os.environ.get("MEDIA_FUZZ_ITERS", "0")]]
            if "-DSR_H264_FFMPEG" in os.environ.get("CFLAGS", "").split():
                args.append(["--hold-groups"])
        for arguments in args:
            done = run_child([str(build / name / exe), *arguments], env=os.environ.copy())
            # Audio reports its tests on stdout. Its device log includes PID and live queue levels.
            output.write(done.stdout if name == "audio" else done.stdout + "\n" + done.stderr)
    result = output.getvalue().replace(str(build), "<BUILD>")
    result = re.sub(r"\bSR_HOST=(?:0x)+[0-9a-fA-F]+", "SR_HOST=<HOST_ADDR>", result)
    if name == "audio":
        # audio_sdl3.c checks the interval and the exact retry value before it prints PASS.
        result = re.sub(r" starved_ms=\d+\.\d+", "", result)
        result = re.sub(r" starved_ns=(\d+) expected=\1\b", "", result)
    elif name == "audio-resampler":
        result = re.sub(r" passes_ns=[0-9,]+", "", result)
    elif name == "psmf-media":
        result = re.sub(r"\[h264 @ (?:0x)?[0-9a-fA-F]+\]", "[h264]", result)
    return result


def _run_direct(command: list[str], output_dir: Path, enabled: bool) -> dict[str, Any]:
    output_dir.mkdir(parents=True, exist_ok=True)
    _clear_outputs(output_dir)
    env = _perf_environment(output_dir, enabled)
    started = time.perf_counter()
    completed = subprocess.run(command, cwd=ROOT, env=env, check=False,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               text=True, encoding="utf-8", errors="replace")
    duration = time.perf_counter() - started
    summary_path = output_dir / "perf.json"
    status = _status_from_returncode(completed.returncode)
    if enabled and completed.returncode == 0 and not summary_path.exists():
        status = "FAIL"
    return {
        "status": status,
        "returncode": completed.returncode,
        "duration_s": duration,
        "summary_exists": summary_path.exists(),
        "output": completed.stdout[-4000:],
    }


def _run_overhead(make: str, python: str, output_root: Path, samples: int,
                  build_prefix: str, make_assignments: tuple[str, ...] = ()) -> dict[str, Any]:
    build = _run_one(make, python, "overhead-build", ("production-smoke-gap",), output_root, False,
                     build_prefix, build_root=build_prefix, make_assignments=make_assignments)
    if build["status"] != "PASS":
        return {"status": "BLOCKED", "build": build, "ratio": None}
    command = [
        python,
        str(ROOT / "tests" / "fixtures" / "production_smoke" / "generate.py"),
        "run",
        "--build-dir",
        str(ROOT / build_prefix / "production-smoke-gap"),
        "--mode",
        "aot-gap",
    ]
    measured: dict[str, list[dict[str, Any]]] = {"disabled": [], "enabled": []}
    # Alternate disabled and enabled runs (A B A B ...) so host load that drifts during
    # the series lands on both arms instead of on whichever block ran second.
    for index in range(samples):
        for enabled in (False, True):
            label = "enabled" if enabled else "disabled"
            measured[label].append(
                _run_direct(command, output_root / f"overhead-{label}-{index}", enabled))
    if any(run["status"] != "PASS" for group in measured.values() for run in group):
        return {"status": "BLOCKED", "build": build, **measured, "ratio": None}
    disabled_median = statistics.median(run["duration_s"] for run in measured["disabled"])
    enabled_median = statistics.median(run["duration_s"] for run in measured["enabled"])
    return {
        "status": "PASS",
        "build": build,
        **measured,
        "disabled_median_s": disabled_median,
        "enabled_median_s": enabled_median,
        "ratio": enabled_median / disabled_median if disabled_median else None,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Run the public source-owned SR_PERF benchmark matrix")
    parser.add_argument("--make", default=os.environ.get("MAKE", "mingw32-make"))
    parser.add_argument("--python", default=sys.executable)
    parser.add_argument("--output", type=Path, default=ROOT / "build" / "perf-benchmark")
    parser.add_argument("--build-prefix", default="build/perf-benchmark",
                        help="make-relative BUILD_DIR and BUILD_ROOT root; give each compiler its "
                             "own so a candidate never reuses another compiler's objects")
    parser.add_argument("--make-arg", action="append", default=[], metavar="NAME=VALUE",
                        help="pass a Make variable assignment to every workload build")
    parser.add_argument("--overhead", action="store_true")
    parser.add_argument("--runtime-repeats", type=int, default=0,
                        help="after each build and check, time this many runs of the finished workload")
    parser.add_argument("--samples", type=int, default=3)
    args = parser.parse_args(argv)
    make = _make_name(args.make)
    if shutil.which(make) is None:
        print(f"error: make executable not found: {args.make}", file=sys.stderr)
        return 2
    if args.samples < 1:
        parser.error("--samples must be positive")
    if args.runtime_repeats < 0:
        parser.error("--runtime-repeats must be non-negative")
    args.build_prefix = args.build_prefix.rstrip("/")
    if not args.build_prefix:
        parser.error("--build-prefix must name a directory")
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    runs = [_run_one(make, args.python, name, targets, args.output, True, args.build_prefix,
                     make_assignments=tuple(args.make_arg))
            for name, targets in WORKLOADS]
    if args.runtime_repeats:
        for run in runs:
            if run["status"] != "PASS":
                continue
            name = run["name"]
            try:
                samples = [_runtime_sample(name, ROOT / args.build_prefix, args.output / name / str(i))
                           for i in range(args.runtime_repeats)]
                run["samples"] = samples
                if len({(s["result_sha256"], s["aot_instruction_count"], s["interpreter_instructions"])
                        for s in samples}) != 1:
                    raise RuntimeError(f"{name} results differ between runs")
            except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as exc:
                run["status"] = "FAIL"
                run["output"] += f"\n{name} timing failed: {exc}"
    result: dict[str, Any] = {
        "schema": "nakagawa-perf-benchmark-v1",
        "public_source_owned": True,
        "runs": runs,
    }
    if args.overhead:
        result["overhead"] = _run_overhead(make, args.python, args.output, args.samples,
                                           args.build_prefix, tuple(args.make_arg))
    report_path = args.output / "benchmark.json"
    report_path.write_text(json.dumps(result, indent=2, sort_keys=True), encoding="utf-8")
    print(json.dumps(result, indent=2, sort_keys=True))
    counts = {status: sum(1 for run in runs if run["status"] == status)
              for status in ("PASS", "SKIP", "FAIL")}
    print("perf-benchmark: " + " ".join(f"{status}={count}" for status, count in counts.items()),
          file=sys.stderr)
    failed = counts["FAIL"] > 0
    if args.overhead and result["overhead"]["status"] != "PASS":
        failed = True
    if failed:
        return 1
    if counts["PASS"] == 0:
        # SKIP is not a pass: a matrix in which every workload declined measured nothing.
        print("perf-benchmark: no workload ran; nothing was measured", file=sys.stderr)
        return 77
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
