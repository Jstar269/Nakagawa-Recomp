#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Present cadence and cost attribution for one SR_PERF run, or a diff of two runs.

A run is read from two files that the same run produced:

- the perf summary written through ``SR_PERF_JSON`` (schema ``nakagawa-perf-v1``, written by
  ``write_summary`` in ``src/rt/perf.c``). It is loaded and validated by
  ``perf_summary_diff.load_summary``, so an unknown schema or a malformed field is refused;
- the stderr log, captured with ``SR_PERF=1`` and ``SR_PRESENT_TRACE=1``. ``SR_PERF`` prints the
  one-second ``PERF`` and ``PERF_ATTRIB`` lines (``report_if_due`` in ``src/rt/perf.c``).
  ``SR_PRESENT_TRACE`` prints one ``HOST_PRESENT_SUBMITTED`` line per frame the presenter
  accepted (``display_present_frame`` in ``src/rt/hle.c``). Other lines are ignored and counted.

Definitions
- A present is one ``HOST_PRESENT_SUBMITTED`` line. ``f`` is the vblank counter when it was
  printed and ``buf`` is the framebuffer address the guest displayed.
- A new frame (flip) is a present whose ``buf`` differs from the previous present's ``buf``.
  The first present is a new frame. It sets the baseline and has no interval.
- A re-present is a present whose ``buf`` equals the previous present's ``buf``. A game that
  redraws into one buffer without changing its address is counted as re-presents, so the new
  frame count is a lower bound on distinct frames.
- A vblank interval is the difference in ``f`` between consecutive new frames: the number of
  vblanks from one new frame to the next. ``s_vcount`` only increases within a run, so a
  decrease in ``f`` is reported as non-monotonic. That interval is excluded rather than clamped,
  and the lower ``f`` becomes the new baseline.
- The median is the mean of the two middle values for an even count. p95 and p99 are
  nearest-rank: the value at 1-based rank ``ceil(p * n / 100)``. Fewer than two intervals makes
  every interval statistic ``n/a``.
- Implied frames per second are ``59.94 / median`` and ``59.94 / mean`` vblanks per new frame.
  Either is ``n/a`` when its statistic is zero or missing.
- A cost share is ``cost_ms / wall_ms`` over the complete one-second intervals. A ``PERF`` line
  and a ``PERF_ATTRIB`` line are paired by order. ``cpu`` is ``cpu_ms`` from ``PERF``; ``aot`` is
  ``aot_ms`` and ``ge_cpu`` is ``ge_cpu_ms`` from ``PERF_ATTRIB``. The three shares overlap and
  must not be added: ``aot`` and ``cpu`` are both measured while the guest runs, ``cpu`` is guest
  time minus GE waits, presenter time and guest idle, and ``ge_cpu`` wraps ``ge_run_list``, which
  the GE HLE handlers in ``src/rt/hle.c`` call. The final partial second is never printed to
  stderr, so the telemetry shares cover whole seconds. The whole-run shares come from the summary.

Release baseline (--flip-baseline FRAMES.csv)
With verified benchmark evidence, report flips per wall second and the median and nearest-rank
p95 wall milliseconds between consecutive flips within each guarded window. One complete
interval suffices here. A refused baseline exits with status 2 without writing a report.

Release baseline job (--release-baseline PLAN.json --candidate COMMIT --baseline-out FOLDER)
Launch every planned title and mode until the planned number of runs is accepted, and print the
rows docs/COMPATIBILITY.md needs. Each run passes the guards above and the checks of its build,
mode, renderer, cheats and host load. A refused run is named with its code and left out of every
number; an arm short of its runs gets no row, and the exit status is 1. The game, disc and
settings in a row are the ones the package and the run recorded. The same command continues an
interrupted job; a changed plan or input starts another baseline. docs/DEBUGGING.md describes the plan.

Malformed lines
A line that carries the ``HOST_PRESENT_SUBMITTED`` tag, or starts with a telemetry tag, but does
not match the emitter's format is counted as malformed and listed with its line number. It is
never skipped silently. A line longer than ``MAX_LINE_CHARS`` is read in bounded pieces; it is
malformed when its head carries a tag and ignored otherwise.

Exit status: 0 when both inputs were read and the report was written, even when the report
carries warnings. 2 with an ``error:`` message when an input is missing, unreadable, not UTF-8
or refused by the summary validator.
"""

from __future__ import annotations

import argparse
import ctypes
from datetime import datetime, timezone
import hashlib
import json
import math
import os
import platform
import re
import secrets
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from collections import Counter
from collections.abc import Iterator
from itertools import pairwise
from pathlib import Path
from typing import Any, TextIO, cast

try:
    from perf_summary_diff import PerfSummaryError, load_summary
except ModuleNotFoundError:
    from tools.perf_summary_diff import PerfSummaryError, load_summary

try:
    from picture_gate import inside_tracked_checkout
except ModuleNotFoundError:
    from tools.picture_gate import inside_tracked_checkout

try:
    from soak_audit import AUDIOSTAT_HOST, ROUTE_OK
except ModuleNotFoundError:
    from tools.soak_audit import AUDIOSTAT_HOST, ROUTE_OK

SCHEMA = "nakagawa-perf-attribution-v1"
DIFF_SCHEMA = "nakagawa-perf-attribution-diff-v1"
VBLANK_HZ = 59.94
MIN_INTERVALS = 2
MAX_LINE_CHARS = 4096
MAX_EXAMPLES = 5
UINT32_MAX = 0xFFFFFFFF
PRESENT_TAG = "HOST_PRESENT_SUBMITTED"
FRAMES_HEADER = (
    "vcount,vblanks,work_ms,wall_ms,guest_ms,aot_ms,interp_ms,ge_cpu_ms,ge_cpu_calls,ge_wait_ms,ge_waits,"
    "readback_waits,vk_submit_ms,vk_wait_ms,vk_readback_ms,vk_pipeline_ms,vk_pipeline_creations,"
    "texture_decode_ms,texture_decodes,storage_ms,atrac_ms,h264_ms,audio_mix_ms,present_ms,sched_switches"
)
GPU_HEADER = ",gpu_ms,gpu_render_ms,gpu_snapshot_ms,gpu_upload_ms,gpu_readback_ms,gpu_other_ms,gpu_present_ms"
PERF_TAG = "PERF vblank_total="
ATTRIB_TAG = "PERF_ATTRIB aot_ms="

_MS = r"[0-9]+\.[0-9]{3}"
_COUNT = r"[0-9]+"

# (key, value shape) in the order report_if_due prints them (src/rt/perf.c).
PERF_FIELDS: tuple[tuple[str, str], ...] = (
    ("vblank_total", _COUNT), ("wall_ms", _MS), ("fps", _MS), ("frame_ms", _MS),
    ("vblank_hz", _MS), ("cpu_ms", _MS), ("ge_wait_ms", _MS), ("present_ms", _MS),
    ("idle_ms", _MS), ("submits", _COUNT), ("ge_submits", _COUNT),
    ("present_submits", _COUNT), ("waits", _COUNT), ("readback_waits", _COUNT),
    ("present_skips", _COUNT), ("present_wait_ms", _MS), ("target30", "yes|no"),
)
ATTRIB_FIELDS: tuple[tuple[str, str], ...] = (
    ("aot_ms", _MS), ("aot_calls", _COUNT), ("aot_instructions", _COUNT), ("interp_ms", _MS),
    ("interp_calls", _COUNT), ("interp_instructions", _COUNT), ("aot_to_interp", _COUNT),
    ("interp_to_aot", _COUNT), ("vfpu_ms", _MS), ("ge_cpu_ms", _MS), ("vk_submit_ms", _MS),
    ("vk_wait_ms", _MS), ("texture_decode_ms", _MS), ("iso_read_ms", _MS), ("vfs_read_ms", _MS),
    ("h264_ms", _MS), ("atrac_ms", _MS), ("mix_ms", _MS), ("output_ms", _MS),
)


def _line_pattern(head: str, fields: tuple[tuple[str, str], ...]) -> re.Pattern[str]:
    body = " ".join(f"{key}=(?P<{key}>{shape})" for key, shape in fields)
    return re.compile(f"{re.escape(head)} {body}")


# src/rt/hle.c, display_present_frame: "HOST_PRESENT_SUBMITTED f=%u buf=0x%08x fmt=%d stride=%d".
PRESENT_PATTERN = re.compile(
    r"HOST_PRESENT_SUBMITTED f=(?P<f>[0-9]+) buf=0x(?P<buf>[0-9a-fA-F]{8}) "
    r"fmt=(?P<fmt>-?[0-9]+) stride=(?P<stride>-?[0-9]+)"
)
PERF_PATTERN = _line_pattern("PERF", PERF_FIELDS)
ATTRIB_PATTERN = _line_pattern("PERF_ATTRIB", ATTRIB_FIELDS)

# What a run says about itself. src/rt/hle_route.c (sr_timing_package_activate), src/core/nk_shared_helpers.c
# (nk_render_path_event_format), src/rt/ace.c, src/rt/gpu_sdl3vk/sdl3vk.c and ge_gpu.c print these lines.
RUN_STATE_PATTERN = re.compile(
    r"BOOT_EVENT phase=timing_active package=(?P<timing_package>\S+)"
    r"|BOOT_EVENT phase=render_path (?P<render_path>presenter=\S+ ge=\S+ fallback=\S+)"
    r"|ACE_MODE: exit \((?P<ace_line>.+); rate [^;]*\)$"
    r"|ACE_MODE: (?P<ace_unavailable>\w+) unavailable \("
    r"|sdl3vk: using (?P<gpu>\S.*)"
    r"|sdl3vk: init ok \((?P<picture>[0-9]+x[0-9]+) swapchain"
    r"|sdl3vk: swapchain (?:re)?created: present mode (?P<present_mode>\S+ \(VSync o(?:n|ff))"
    r"|gegpu: render scale (?P<scale>[0-9]+x) "
    r"|gegpu: pipeline cache: (?!exit)(?P<pipeline_cache>\w+)"
    r"|sdl3vk: fullscreen (?P<fullscreen_change>on|off)$"
)
BENCHMARK_MAX_WINDOWS = 64
BENCHMARK_EVIDENCE_LIMIT = 65536
_BENCH_ID = r"[a-zA-Z0-9_-]{1,64}"
_BENCH_INT = r"[0-9]{1,20}"
_SHA256 = r"[0-9a-f]{64}"
_BENCH_MODE = r"load|ge\.vertex_cache"
LOAD_COUNTERS = ("iso_reads", "iso_bytes", "iso_ns", "vfs_reads", "vfs_ns", "umd_us",
                 "present_submits", "idle_ns", "audio_frames")
BENCHMARK_PATTERNS = {
    "PERF_BENCH_BEGIN": _line_pattern("PERF_BENCH_BEGIN", (
        ("run_id", _BENCH_ID), ("origin_ns", _BENCH_INT), ("planned", _BENCH_INT), ("mode", _BENCH_MODE),
        ("runtime_sha256", _SHA256), ("runtime_pid", _BENCH_INT), ("route_sha256", _SHA256),
    )),
    "PERF_LOAD": _line_pattern("PERF_LOAD", (
        ("id", _BENCH_INT), ("edge", "begin|end"), ("step", _BENCH_INT), ("wall_ns", _BENCH_INT),
        ("vblank", _BENCH_INT), ("guest_us", _BENCH_INT), ("paced", "0|1"), ("clock_epoch", _BENCH_INT),
        *((name, _BENCH_INT) for name in LOAD_COUNTERS),
    )),
    "PERF_AB": _line_pattern("PERF_AB", (
        ("id", _BENCH_INT), ("path", r"ge\.vertex_cache"), ("arm", "A|B"),
        ("eligible", _BENCH_INT), ("hits", _BENCH_INT),
    )),
    "PERF_BENCH_END": _line_pattern("PERF_BENCH_END", (
        ("run_id", _BENCH_ID), ("completed", _BENCH_INT),
    )),
}

# Metric rows shared by the Markdown tables and the diff: (section, label, key, kind).
METRICS: tuple[tuple[str, str, str, str], ...] = (
    ("Presents", "Log lines read", "log.lines", "count"),
    ("Presents", "Lines not of a read kind (ignored)", "log.ignored_lines", "count"),
    ("Presents", "HOST_PRESENT_SUBMITTED lines (well formed)", "presents.well_formed", "count"),
    ("Presents", "New frames (flips; the first present counts)", "presents.new_frames", "count"),
    ("Presents", "Re-presents (same buf as the previous present)", "presents.re_presents", "count"),
    ("Presents", "Malformed HOST_PRESENT_SUBMITTED lines", "presents.malformed_lines", "count"),
    ("Presents", "Presents with f below the previous present", "presents.non_monotonic", "count"),
    ("Presents", "Vblank intervals excluded for a decrease in f", "presents.excluded_intervals", "count"),
    ("Vblanks per new frame", "Intervals", "vblank_intervals.intervals", "count"),
    ("Vblanks per new frame", "Median (p50)", "vblank_intervals.median", "float"),
    ("Vblanks per new frame", "p95 (nearest rank)", "vblank_intervals.p95", "float"),
    ("Vblanks per new frame", "p99 (nearest rank)", "vblank_intervals.p99", "float"),
    ("Vblanks per new frame", "Mean", "vblank_intervals.mean", "float"),
    ("Vblanks per new frame", "Implied fps, 59.94 / median", "vblank_intervals.implied_fps_median", "float"),
    ("Vblanks per new frame", "Implied fps, 59.94 / mean", "vblank_intervals.implied_fps_mean", "float"),
    ("Cost share, one-second intervals", "Complete intervals (PERF and PERF_ATTRIB paired)",
     "telemetry.intervals", "count"),
    ("Cost share, one-second intervals", "Wall ms over those intervals", "telemetry.wall_ms", "ms"),
    ("Cost share, one-second intervals", "cpu_ms, share of wall", "cost_share.cpu.share", "percent"),
    ("Cost share, one-second intervals", "ge_cpu_ms, share of wall", "cost_share.ge_cpu.share", "percent"),
    ("Cost share, one-second intervals", "aot_ms, share of wall", "cost_share.aot.share", "percent"),
    ("Cost share, one-second intervals", "Unpaired PERF or PERF_ATTRIB lines", "telemetry.unpaired_lines", "count"),
    ("Cost share, one-second intervals", "Malformed PERF or PERF_ATTRIB lines", "telemetry.malformed_lines", "count"),
    ("Whole run, from the perf summary", "wall_ns, in ms", "summary.wall_ms", "ms"),
    ("Whole run, from the perf summary", "vblanks.count", "summary.vblanks", "count"),
    ("Whole run, from the perf summary", "vblanks.presents", "summary.presents", "count"),
    ("Whole run, from the perf summary", "guest.ns, share of wall", "summary.guest_share", "percent"),
    ("Whole run, from the perf summary", "guest.aot_ns, share of wall", "summary.aot_share", "percent"),
    ("Whole run, from the perf summary", "ge.cpu_ns, share of wall", "summary.ge_cpu_share", "percent"),
)

DEFINITIONS: tuple[str, ...] = (
    "New frame: a present whose `buf` differs from the previous present's `buf`. The first present counts.",
    "Re-present: a present whose `buf` equals the previous present's `buf`.",
    "Vblanks per new frame: the difference in `f` between consecutive new frames. "
    "n/a below two intervals.",
    "Median: mean of the two middle values for an even count. p95 and p99: nearest-rank, "
    "the value at rank ceil(p * n / 100).",
    f"Implied fps: {VBLANK_HZ} divided by the median or the mean of vblanks per new frame.",
    "Cost share: cost_ms / wall_ms over paired one-second PERF and PERF_ATTRIB lines. "
    "The shares overlap and must not be added.",
    "Whole-run shares: the perf summary's guest, aot and ge.cpu times over wall_ns.",
)


class PerfAttributionError(ValueError):
    """An input could not be read or does not match the format this tool reads.

    ``code`` is the refusal's stable name in a release baseline.
    """

    def __init__(self, message: str, code: str = "MEASUREMENT_REFUSED") -> None:
        super().__init__(message)
        self.code = code


def _read_line(handle: TextIO, limit: int, path: Path, line_no: int) -> str:
    try:
        return handle.readline(limit)
    except UnicodeDecodeError as exc:
        raise PerfAttributionError(f"{path}: line {line_no} is not valid UTF-8") from exc


def _read_lines(handle: TextIO, path: Path) -> Iterator[tuple[int, str, bool]]:
    """Yield (line number, text without its newline, overlong) for each physical line.

    An overlong line is yielded as its first MAX_LINE_CHARS + 1 characters with ``overlong``
    set. The rest of that line is read in bounded pieces and discarded.
    """
    limit = MAX_LINE_CHARS + 1
    line_no = 0
    while True:
        line_no += 1
        chunk = _read_line(handle, limit, path, line_no)
        if not chunk:
            return
        if len(chunk) == limit and not chunk.endswith("\n"):
            head = chunk
            while chunk and not chunk.endswith("\n"):
                chunk = _read_line(handle, limit, path, line_no)
            yield line_no, head, True
        else:
            yield line_no, chunk.removesuffix("\n"), False


def _note(bucket: list[str], line_no: int, text: str) -> None:
    if len(bucket) < MAX_EXAMPLES:
        bucket.append(f"line {line_no}: {text}")


class _Scan:
    """One pass over a stderr log. Each line is counted in exactly one bucket."""

    def __init__(self, *, trace_frames: bool = False) -> None:
        self.trace: list[tuple[int, bool]] | None = [] if trace_frames else None
        self.lines = 0
        self.ignored = 0
        self.presents = 0
        self.malformed_presents = 0
        self.malformed_telemetry = 0
        self.new_frames = 0
        self.re_presents = 0
        self.non_monotonic = 0
        self.excluded_intervals = 0
        self.first_f: int | None = None
        self.last_f: int | None = None
        self.intervals: Counter[int] = Counter()
        self.perf_rows: list[tuple[float, float]] = []    # (wall_ms, cpu_ms)
        self.attrib_rows: list[tuple[float, float]] = []  # (aot_ms, ge_cpu_ms)
        self.present_errors: list[str] = []
        self.telemetry_errors: list[str] = []
        self.monotonic_notes: list[str] = []
        self._prev_f: int | None = None
        self._prev_buf: int | None = None
        self._base_f: int | None = None
        self.benchmarks: list[tuple[str, dict[str, Any]]] = []
        self.benchmark_error: str | None = None
        self.route_done: tuple[int, int] | None = None
        self.route_done_count = 0
        self.route_failed = False
        self.auto_load_active = False
        self.auto_load_starts = 0
        self.auto_load_stops = 0
        self.auto_load_out_of_order = False
        self.paused = False
        self.pause_events = 0
        self.cheats = False
        self.ace = "off"
        self.underruns: int | None = None
        self.fill: tuple[int, int] | None = None
        self.site_notes: set[str] = set()
        self.run_state: dict[str, set[str]] = {name: set() for name in RUN_STATE_PATTERN.groupindex}

    def feed(self, line_no: int, text: str, overlong: bool) -> None:
        self.lines += 1
        tag = text.partition(" ")[0]
        if tag in BENCHMARK_PATTERNS or text.startswith("PERF_BENCH_REFUSED"):
            self._feed_benchmark(tag, text, overlong)
            return
        if text in ("AUTO_LOAD: on", "AUTO_LOAD: off") and not overlong:
            active = text.endswith("on")
            self.auto_load_out_of_order |= active == self.auto_load_active
            self.auto_load_active = active
            if active:
                self.auto_load_starts += 1
            else:
                self.auto_load_stops += 1
        if text.startswith(("SR_PAUSE: entered ", "SR_PAUSE: resumed ")) and not overlong:
            self.paused = text.startswith("SR_PAUSE: entered ")
            self.pause_events += 1
        # src/rt/cheats.c prints a CHEATS: line in every run started with cheats on, a refused one included.
        self.cheats |= "CHEATS: " in text
        if text.startswith("ACE_MODE: on "):
            self.ace = "not recorded"  # Until the exit line gives the whole launch line.
        if text.startswith("AUDIOSTAT_HOST:"):
            audio = AUDIOSTAT_HOST.fullmatch(text)
            if audio and audio[1] == "active" and int(audio[3]) > 0:
                self.underruns = int(audio[4])
        if text.startswith("gegpu: Fill presented "):
            if fill := re.fullmatch(r"gegpu: Fill presented (\d+) pictures, (\d+) of them with black wings", text):
                self.fill = int(fill[1]), int(fill[2])
        if text.startswith(("ENHANCEMENT_DATA_SITE_NOT_REACHED:", "ENHANCEMENT_SITE_GATED:",
                            "ENHANCEMENT_DATA_NOT_SERVED:", "ENHANCEMENT_LOAD_PACING:")):
            self.site_notes.add(text.split(" at 0x")[0].split(" was never opened")[0])
        if text.startswith("ENHANCEMENT_LOGIC_SLOWED:"):
            self.site_notes.add("ENHANCEMENT_LOGIC_SLOWED")
        if (event := RUN_STATE_PATTERN.match(text)) and event.lastgroup:
            self.run_state[event.lastgroup].add(event[event.lastgroup])
            if event.lastgroup == "ace_line":
                self.ace = event["ace_line"]
        if text.startswith("ROUTE_OK:"):
            done = ROUTE_OK.fullmatch(text)
            if done is not None and not overlong:
                self.route_done = (int(done[1]), int(done[2]))
                self.route_done_count += 1
        if text.startswith(("ROUTE_FAIL:", "SEMANTIC_BOUNDARY:", "BOOT_EVENT phase=stop",
                            "RUNTIME_NO_NEW_FRAMES:", "NATIVE_CRASH:")):
            self.route_failed = True
        if overlong:
            if PRESENT_TAG in text:
                self._reject_present(line_no, f"line is longer than {MAX_LINE_CHARS} characters")
            elif text.startswith((PERF_TAG, ATTRIB_TAG)):
                self._reject_telemetry(line_no, f"line is longer than {MAX_LINE_CHARS} characters")
            else:
                self.ignored += 1
        elif PRESENT_TAG in text:
            self._feed_present(line_no, text)
        elif text.startswith(PERF_TAG):
            match = PERF_PATTERN.fullmatch(text)
            if match is None:
                self._reject_telemetry(line_no, "PERF line does not match the emitter format")
            else:
                self.perf_rows.append((float(match["wall_ms"]), float(match["cpu_ms"])))
        elif text.startswith(ATTRIB_TAG):
            match = ATTRIB_PATTERN.fullmatch(text)
            if match is None:
                self._reject_telemetry(line_no, "PERF_ATTRIB line does not match the emitter format")
            else:
                self.attrib_rows.append((float(match["aot_ms"]), float(match["ge_cpu_ms"])))
        else:
            self.ignored += 1

    def _feed_benchmark(self, tag: str, text: str, overlong: bool) -> None:
        if self.benchmark_error is not None:
            return
        if self.route_done_count:
            self.benchmark_error = "benchmark record followed route completion"
            return
        if tag not in BENCHMARK_PATTERNS:
            self.benchmark_error = "the runtime refused the benchmark"
            return
        match = None if overlong else BENCHMARK_PATTERNS[tag].fullmatch(text)
        if match is None:
            self.benchmark_error = f"malformed {tag} record"
            return
        if len(self.benchmarks) >= 3 * BENCHMARK_MAX_WINDOWS + 2:
            self.benchmark_error = "too many benchmark records"
            return
        fields = {key: int(value) if value.isdecimal() and key not in ("run_id", "runtime_sha256", "route_sha256") else value
                  for key, value in match.groupdict().items()}
        if any(type(value) is int and value > 0xFFFFFFFFFFFFFFFF for value in fields.values()):
            self.benchmark_error = f"{tag} counter exceeds 64 bits"
            return
        if tag == "PERF_LOAD":
            if self.trace is not None:
                fields["present_index"] = self.presents
                fields["flip_index"] = self.new_frames
            fields["auto_load_starts"] = self.auto_load_starts
            fields["auto_load_stops"] = self.auto_load_stops
            fields["auto_load_active"] = self.auto_load_active
            fields["paused"] = self.paused
            fields["pause_events"] = self.pause_events
        self.benchmarks.append((tag, fields))

    def _reject_present(self, line_no: int, reason: str) -> None:
        self.malformed_presents += 1
        _note(self.present_errors, line_no, reason)

    def _reject_telemetry(self, line_no: int, reason: str) -> None:
        self.malformed_telemetry += 1
        _note(self.telemetry_errors, line_no, reason)

    def _feed_present(self, line_no: int, text: str) -> None:
        match = PRESENT_PATTERN.fullmatch(text)
        if match is None:
            self._reject_present(line_no, "does not match the HOST_PRESENT_SUBMITTED format")
            return
        f = int(match["f"])
        buf = int(match["buf"], 16)
        fmt = int(match["fmt"])
        stride = int(match["stride"])
        # The emitter prints only frames display_host_span_valid accepted: a non-zero
        # address, fmt 0..3 and a positive stride. Any other value is not what it prints.
        if f > UINT32_MAX:
            self._reject_present(line_no, "f does not fit in 32 bits")
        elif buf == 0:
            self._reject_present(line_no, "buf is zero")
        elif not 0 <= fmt <= 3:
            self._reject_present(line_no, f"fmt={fmt} is outside 0..3")
        elif stride <= 0:
            self._reject_present(line_no, f"stride={stride} is not positive")
        else:
            self._present(line_no, f, buf)

    def _present(self, line_no: int, f: int, buf: int) -> None:
        self.presents += 1
        if self.first_f is None:
            self.first_f = f
        self.last_f = f
        if self._prev_f is not None and f < self._prev_f:
            self.non_monotonic += 1
            _note(self.monotonic_notes, line_no, f"f={f} is below the previous present's f={self._prev_f}")
        flip = self._prev_buf is None or buf != self._prev_buf
        if self.trace is not None:
            self.trace.append((f, flip))
        if flip:
            self.new_frames += 1
            if self._base_f is not None:
                if f >= self._base_f:
                    self.intervals[f - self._base_f] += 1
                else:
                    self.excluded_intervals += 1
                    _note(self.monotonic_notes, line_no,
                          f"new frame f={f} is below the previous new frame's f={self._base_f}; "
                          "interval excluded")
            self._base_f = f
        else:
            self.re_presents += 1
        self._prev_f = f
        self._prev_buf = buf


def scan_log(path: Path, *, trace_frames: bool = False) -> _Scan:
    try:
        handle = path.open(encoding="utf-8")
    except OSError as exc:
        raise PerfAttributionError(f"{path}: cannot read stderr log: {exc.strerror or exc}") from exc
    scan = _Scan(trace_frames=trace_frames)
    with handle:
        for line_no, text, overlong in _read_lines(handle, path):
            scan.feed(line_no, text, overlong)
    return scan


def _kth(ordered: list[tuple[int, int]], rank: int) -> int:
    """Return the value at 0-based ``rank`` of a sample given as sorted (value, count) pairs."""
    seen = 0
    for value, occurrences in ordered:
        seen += occurrences
        if rank < seen:
            return value
    raise PerfAttributionError(f"rank {rank} is outside the sample")


def _interval_stats(intervals: Counter[int]) -> dict[str, Any]:
    count = sum(intervals.values())
    stats: dict[str, Any] = {
        "intervals": count, "median": None, "p95": None, "p99": None, "mean": None,
        "implied_fps_median": None, "implied_fps_mean": None,
    }
    if count < MIN_INTERVALS:
        return stats
    ordered = sorted(intervals.items())
    if count % 2:
        median = float(_kth(ordered, count // 2))
    else:
        median = (_kth(ordered, count // 2 - 1) + _kth(ordered, count // 2)) / 2
    mean = sum(value * occurrences for value, occurrences in ordered) / count
    stats.update(
        median=median,
        # Nearest rank, 1-based: ceil(p * n / 100), computed in integers.
        p95=float(_kth(ordered, (95 * count + 99) // 100 - 1)),
        p99=float(_kth(ordered, (99 * count + 99) // 100 - 1)),
        mean=mean,
        implied_fps_median=VBLANK_HZ / median if median else None,
        implied_fps_mean=VBLANK_HZ / mean if mean else None,
    )
    return stats


def _share(part: float | None, whole: float | None) -> float | None:
    if part is None or not whole:
        return None
    return part / whole


def _cost_block(perf_rows: list[tuple[float, float]],
                attrib_rows: list[tuple[float, float]]) -> tuple[dict[str, Any], dict[str, Any]]:
    pairs = min(len(perf_rows), len(attrib_rows))
    wall = cpu = aot = ge_cpu = None
    if pairs:
        wall = sum(row[0] for row in perf_rows[:pairs])
        cpu = sum(row[1] for row in perf_rows[:pairs])
        aot = sum(row[0] for row in attrib_rows[:pairs])
        ge_cpu = sum(row[1] for row in attrib_rows[:pairs])
    telemetry = {
        "intervals": pairs,
        "unpaired_lines": abs(len(perf_rows) - len(attrib_rows)),
        "wall_ms": wall,
    }
    cost = {
        "cpu": {"ms": cpu, "share": _share(cpu, wall)},
        "ge_cpu": {"ms": ge_cpu, "share": _share(ge_cpu, wall)},
        "aot": {"ms": aot, "share": _share(aot, wall)},
    }
    return telemetry, cost


def _count(value: Any, path: str) -> int:
    if not isinstance(value, int) or isinstance(value, bool) or value < 0:
        raise PerfAttributionError(f"{path}: expected a non-negative integer")
    return value


def _summary_block(summary: dict[str, Any]) -> dict[str, Any]:
    # perf_summary_diff.validate_summary does not check every field this report reads
    # (vblanks.*, guest.ns), so each one is checked here rather than defaulted.
    wall_ns = _count(summary["wall_ns"], "$.wall_ns")
    guest_ns = _count(summary["guest"]["ns"], "$.guest.ns")
    aot_ns = _count(summary["guest"]["aot_ns"], "$.guest.aot_ns")
    ge_cpu_ns = _count(summary["ge"]["cpu_ns"], "$.ge.cpu_ns")
    return {
        "wall_ms": wall_ns / 1_000_000,
        "vblanks": _count(summary["vblanks"].get("count"), "$.vblanks.count"),
        "presents": _count(summary["vblanks"].get("presents"), "$.vblanks.presents"),
        "guest_share": _share(guest_ns, wall_ns),
        "aot_share": _share(aot_ns, wall_ns),
        "ge_cpu_share": _share(ge_cpu_ns, wall_ns),
    }


def _warnings(scan: _Scan, telemetry: dict[str, Any], intervals: dict[str, Any]) -> list[str]:
    warnings: list[str] = []
    if scan.presents + scan.malformed_presents == 0:
        warnings.append("no HOST_PRESENT_SUBMITTED lines: run with SR_PRESENT_TRACE=1")
    if scan.malformed_presents:
        warnings.append(f"{scan.malformed_presents} malformed HOST_PRESENT_SUBMITTED line(s), "
                        "not counted as presents: " + "; ".join(scan.present_errors))
    if scan.non_monotonic:
        warnings.append(f"{scan.non_monotonic} present(s) with f below the previous present. The "
                        "vblank counter only increases within one run, so the log holds out-of-order "
                        "lines or more than one run: " + "; ".join(scan.monotonic_notes))
    if scan.excluded_intervals:
        warnings.append(f"{scan.excluded_intervals} vblank interval(s) excluded because f fell "
                        "below the previous new frame")
    if scan.malformed_telemetry:
        warnings.append(f"{scan.malformed_telemetry} malformed PERF or PERF_ATTRIB line(s), not used "
                        "in the cost shares: " + "; ".join(scan.telemetry_errors))
    if not scan.perf_rows and not scan.attrib_rows:
        warnings.append("no PERF or PERF_ATTRIB lines: run with SR_PERF=1 to get cost shares")
    if telemetry["unpaired_lines"]:
        warnings.append(f"{telemetry['unpaired_lines']} unpaired PERF or PERF_ATTRIB line(s) left out "
                        "of the cost shares")
    if intervals["intervals"] < MIN_INTERVALS:
        warnings.append(f"{intervals['intervals']} vblank interval(s); the vblank statistics need "
                        f"{MIN_INTERVALS} and are n/a")
    return warnings


def _benchmark_windows(scan: _Scan, summary: dict[str, Any]) -> dict[str, Any]:
    if scan.benchmark_error is not None:
        raise PerfAttributionError(scan.benchmark_error, "TRACE_INCOMPLETE")
    bench = summary.get("benchmark")
    if not isinstance(bench, dict) or bench.get("valid") is not True:
        raise PerfAttributionError("missing or invalid benchmark summary", "TRACE_INCOMPLETE")
    records = iter(scan.benchmarks)
    header_tag, header = next(records, ("", {}))
    if (header_tag != "PERF_BENCH_BEGIN" or header["origin_ns"] == 0
            or not 1 <= header["runtime_pid"] <= UINT32_MAX):
        raise PerfAttributionError("missing benchmark start", "TRACE_INCOMPLETE")
    if any(type(bench.get(key)) is not type(value) or bench[key] != value for key, value in header.items()):
        raise PerfAttributionError("benchmark log and summary identifiers disagree", "TRACE_INCOMPLETE")
    if not 1 <= header["planned"] <= BENCHMARK_MAX_WINDOWS:
        raise PerfAttributionError("invalid benchmark window count")
    ab = header["mode"] == "ge.vertex_cache"
    if ab and header["planned"] % 2:
        raise PerfAttributionError("missing A/B arm")
    rows: list[dict[str, Any]] = []
    previous: dict[str, Any] | None = None
    for ordinal in range(1, header["planned"] + 1):
        bt, begin = next(records, ("", {}))
        et, end = next(records, ("", {}))
        if (bt != "PERF_LOAD" or et != "PERF_LOAD" or begin["id"] != ordinal or end["id"] != ordinal
                or begin["edge"] != "begin" or end["edge"] != "end"):
            raise PerfAttributionError(f"window {ordinal}: missing, duplicate or crossed edge", "TRACE_INCOMPLETE")
        if not 1 <= begin["step"] < end["step"] <= 4096:
            raise PerfAttributionError(f"window {ordinal}: invalid route steps")
        if not begin["wall_ns"] < end["wall_ns"] <= summary["wall_ns"]:
            raise PerfAttributionError(f"window {ordinal}: invalid wall time", "CLOCK_AMBIGUOUS")
        monotonic = ("vblank", "guest_us", "wall_ns", *LOAD_COUNTERS)
        if (any(begin[key] > end[key] for key in monotonic) or end["vblank"] > UINT32_MAX
                or previous is not None and (previous["step"] >= begin["step"]
                                             or any(previous[key] > begin[key] for key in monotonic))):
            raise PerfAttributionError(f"window {ordinal}: observation moved backwards", "CLOCK_AMBIGUOUS")
        row: dict[str, Any] = {
            "id": ordinal,
            "begin_step": begin["step"], "end_step": end["step"],
            "begin_wall_ns": begin["wall_ns"], "end_wall_ns": end["wall_ns"],
            "paced": begin["paced"] == end["paced"] == 1,
            "clock_changes": end["clock_epoch"] - begin["clock_epoch"],
            "paused": begin["paused"] or end["paused"] or end["pause_events"] != begin["pause_events"],
            "automatic_loads": end["auto_load_starts"] - begin["auto_load_starts"],
            "automatic_load_balanced": (
                not scan.auto_load_out_of_order and not begin["auto_load_active"] and not end["auto_load_active"]
                and end["auto_load_starts"] - begin["auto_load_starts"] ==
                    end["auto_load_stops"] - begin["auto_load_stops"]),
            **{key: end[key] - begin[key] for key in monotonic},
        }
        if ab:
            arm_tag, arm = next(records, ("", {}))
            expected_arm = "A" if ordinal % 2 else "B"
            if arm_tag != "PERF_AB" or arm["id"] != ordinal or arm["arm"] != expected_arm:
                raise PerfAttributionError(f"window {ordinal}: missing or out-of-order A/B arm")
            row["arm"] = arm
        previous = end
        rows.append(row)
    count = header["planned"]
    footer_tag, footer = next(records, ("", {}))
    if (footer_tag != "PERF_BENCH_END" or footer != {"run_id": header["run_id"], "completed": count}
            or next(records, None) is not None or type(bench.get("completed")) is not int
            or bench["completed"] != count):
        raise PerfAttributionError("missing or mismatched benchmark completion", "TRACE_INCOMPLETE")
    if (scan.route_failed or scan.route_done_count != 1 or scan.route_done is None or previous is None
            or scan.route_done[0] < previous["step"] or scan.route_done[1] < previous["vblank"]):
        raise PerfAttributionError("benchmark lacks a successful route completion", "ROUTE_FAILED")
    return {**header, "windows": rows}


def _file_sha256(path: Path) -> str:
    try:
        with path.open("rb") as file:
            return hashlib.file_digest(file, "sha256").hexdigest()
    except OSError as exc:
        raise PerfAttributionError(f"cannot read benchmark input: {exc}") from exc


def _require_benchmark_evidence(
        path: Path, benchmark: dict[str, Any], runtime: Path | None, route: Path | None,
        launcher: Path | None, *, captures: tuple[Path, Path] | None = None) -> None:
    try:
        with path.open(encoding="utf-8") as file:
            text = file.read(BENCHMARK_EVIDENCE_LIMIT + 1)
        if len(text) > BENCHMARK_EVIDENCE_LIMIT:
            raise ValueError("evidence exceeds the input limit")
        evidence = json.loads(text)
    except (OSError, ValueError, RecursionError) as exc:
        raise PerfAttributionError(f"cannot read benchmark evidence: {exc}") from exc
    if not isinstance(evidence, dict) or evidence.get("run_id") != benchmark["run_id"]:
        raise PerfAttributionError("benchmark evidence names another run")
    if type(evidence.get("exit_code")) is not int or evidence["exit_code"] != 0 or evidence.get("timed_out") is not False:
        raise PerfAttributionError("benchmark run failed, timed out or did not record its exit", "RUN_FAILED")
    if runtime is None or _file_sha256(runtime) != benchmark["runtime_sha256"]:
        raise PerfAttributionError("measured runtime executable does not match the candidate", "WRONG_BUILD")
    if route is None or _file_sha256(route) != benchmark["route_sha256"]:
        raise PerfAttributionError("measured route bytes do not match the expected route", "WRONG_ROUTE")
    if captures is not None:
        for key, capture in zip(("present_trace_sha256", "perf_frames_sha256"), captures, strict=True):
            if evidence.get(key) != _file_sha256(capture):
                raise PerfAttributionError(f"missing or mismatched capture digest: {key}", "CAPTURE_CHANGED")
    launch = evidence.get("launch")
    if (not isinstance(launch, dict) or type(launch.get("runtime_pid")) is not int
            or launch["runtime_pid"] != benchmark["runtime_pid"]):
        raise PerfAttributionError("launch evidence does not identify the measured runtime process")
    if launch.get("mode") == "launcher":
        launcher_sha = launch.get("observed_parent_sha256")
        parent_pid = launch.get("observed_parent_pid")
        if (launcher is None or type(parent_pid) is not int or not 1 <= parent_pid <= UINT32_MAX
                or parent_pid == benchmark["runtime_pid"] or launcher_sha == benchmark["runtime_sha256"]
                or launcher_sha != _file_sha256(launcher)):
            raise PerfAttributionError("launcher observation does not match the expected parent executable")
    elif launch.get("mode") != "direct" or launcher is not None:
        raise PerfAttributionError("benchmark launch mode does not match the supplied executables")
    source_commit = evidence.get("operator_source_commit")
    if not isinstance(source_commit, str) or re.fullmatch(r"[0-9a-f]{40}", source_commit) is None:
        raise PerfAttributionError("missing or invalid operator source commit")
    for key in ("cpu", "gpu", "os", "renderer", "vsync", "cache_state"):
        value = evidence.get(key)
        if not isinstance(value, str) or not value.strip() or value.strip().lower() in ("unknown", "unverified"):
            raise PerfAttributionError(f"missing benchmark setting or host identity: {key}")
    windows = benchmark["windows"]
    planned = [[row["begin_step"], row["end_step"]] for row in windows]
    if evidence.get("windows") != planned:
        raise PerfAttributionError("recorded route windows differ from the benchmark plan", "WRONG_ROUTE")
    if any(row["paused"] for row in windows):
        raise PerfAttributionError("a measured window overlapped a runtime pause", "PAUSED")
    load_treatment = evidence.get("load_treatment", "off")
    if load_treatment == "automatic" and benchmark["mode"] == "load":
        if any(not row["paced"] or not row["automatic_load_balanced"]
               or row["clock_changes"] != row["automatic_loads"] or row["automatic_loads"] == 0
               for row in windows):
            raise PerfAttributionError("a window lacks a complete observed Automatic load", "CLOCK_AMBIGUOUS")
    elif load_treatment != "off":
        raise PerfAttributionError("unsupported benchmark load treatment")
    elif any(not row["paced"] or row["clock_changes"] != 0 or row["automatic_loads"] != 0 for row in windows):
        raise PerfAttributionError("a measured window crossed a clock mode change or ran unpaced", "CLOCK_AMBIGUOUS")
    host = evidence.get("host_observation")
    if (not isinstance(host, dict) or host.get("state") != "idle"
            or not isinstance(host.get("basis"), str) or not host["basis"].strip()):
        raise PerfAttributionError("quiet-host observation is missing or reports a busy host", "HOST_NOT_IDLE")
    start, end = host.get("begin_wall_ns"), host.get("end_wall_ns")
    if (type(start) is not int or type(end) is not int or not 0 <= start <= windows[0]["begin_wall_ns"]
            or end < windows[-1]["end_wall_ns"]):
        raise PerfAttributionError("quiet-host evidence does not cover all measured windows", "HOST_NOT_IDLE")
    if benchmark["mode"] == "ge.vertex_cache":
        if evidence["renderer"] != "software":
            raise PerfAttributionError("vertex-cache A/B requires the software GE")
        for a, b in zip(windows[::2], windows[1::2], strict=True):
            reference, optimized = a["arm"], b["arm"]
            if (reference["eligible"] <= 0 or reference["eligible"] != optimized["eligible"]
                    or reference["hits"] != 0 or optimized["hits"] <= 0):
                raise PerfAttributionError(f"windows {a['id']} and {b['id']}: unequal or inactive A/B work")
    benchmark["operator_source_commit"] = source_commit
    benchmark["guard"] = "PASS"


def _work_matches(work: Any, samples: list[int]) -> bool:
    """Can one set of exact CPU readings produce both the CSV and the summary?"""
    if not isinstance(work, dict) or _count(work.get("frames"), "frames.work.frames") != len(samples):
        return False
    total = _count(work.get("ns"), "frames.work.ns")
    maximum = _count(work.get("max_ns"), "frames.work.max_ns")
    if not samples:
        return total == maximum == 0
    # One largest printed sample must be the exact maximum. Every other sample
    # lies within half a printed microsecond and cannot exceed that maximum.
    largest = max(samples)
    if abs(largest - maximum) > 500:
        return False
    samples.remove(largest)
    low = sum(max(0, ns - 500) for ns in samples)
    high = sum(min(maximum, ns + 500) for ns in samples)
    return low <= total - maximum <= high


def _frame_rows(path: Path, summary: dict[str, Any], first: int) -> list[tuple[int, int]]:
    """Match perf.c's whole-run frame counters. The first frame starts the clock without a CSV row."""
    rows = [(first, 0)]  # (VCOUNT, wall microseconds since the previous runtime frame)
    bins = [0] * 5
    work_ns: list[int] = []
    try:
        with path.open(encoding="utf-8") as file:
            lines = _read_lines(file, path)
            _, header, _ = next(lines, (0, "", False))
            if header not in (FRAMES_HEADER, FRAMES_HEADER + GPU_HEADER):
                raise PerfAttributionError("invalid SR_PERF_FRAMES header", "TRACE_INCOMPLETE")
            columns = header.split(",")
            for number, text, overlong in lines:
                fields = text.split(",")
                error = f"SR_PERF_FRAMES line {number}"
                if overlong or len(fields) != len(columns):
                    raise PerfAttributionError(f"{error}: incomplete or oversized row", "TRACE_INCOMPLETE")
                # work_ms can be empty. With GPU queries unavailable all seven GPU fields are empty.
                empty_gpu = text.endswith(",,,,,,,")
                for name, value in zip(columns, fields, strict=True):
                    if not value and (name == "work_ms" or (empty_gpu and name.startswith("gpu_"))):
                        continue
                    pattern = r"[0-9]{1,14}\.[0-9]{3}" if name.endswith("_ms") else r"[0-9]{1,20}"
                    if (not re.fullmatch(pattern, value)
                            or (not name.endswith("_ms") and int(value) > 0xFFFFFFFFFFFFFFFF)):
                        raise PerfAttributionError(f"{error}: invalid {name}")
                if fields[2]:
                    work_ns.append(int(fields[2].replace(".", "")) * 1000)
                f, step = int(fields[0]), int(fields[1])
                us = int(fields[3].replace(".", ""))
                if f > UINT32_MAX or f - rows[-1][0] != step or not us:
                    raise PerfAttributionError(
                        f"{error}: inconsistent present VBlank or wall time", "CLOCK_AMBIGUOUS")
                bins[min(step, 4)] += 1
                rows.append((f, us))
    except OSError as exc:
        raise PerfAttributionError(f"cannot read SR_PERF_FRAMES: {exc}") from exc
    frames = summary.get("frames")
    expected = {"new": len(rows), "intervals": len(rows) - 1, "interval_vblanks": rows[-1][0] - first}
    if (not isinstance(frames, dict)
            or any(type(frames.get(k)) is not int or frames[k] != v for k, v in expected.items())
            or frames.get("intervals_by_vblanks") != bins
            or any(type(n) is not int for n in frames["intervals_by_vblanks"])):
        raise PerfAttributionError("SR_PERF_FRAMES and summary frames counters disagree", "TRACE_INCOMPLETE")
    if not _work_matches(frames.get("work"), work_ns):
        raise PerfAttributionError("SR_PERF_FRAMES and summary frame work disagree", "TRACE_INCOMPLETE")
    return rows


def _flip_times(scan: _Scan, path: Path, summary: dict[str, Any], edges: list[dict[str, Any]], *,
                game_window: bool = False) -> list[int]:
    """Elapsed microseconds at each flip, or at every new game frame inside one route window."""
    trace = scan.trace
    if not trace:
        raise PerfAttributionError("no present trace for the flip baseline", "TRACE_INCOMPLETE")
    rows = _frame_rows(path, summary, trace[0][0])
    # sr_perf_present_frame records every flip and any same-address redraw. Vulkan
    # submissions and completions count different events. A redraw needs a matching
    # repeat in the log. If several repeats could own its row, refuse to guess.
    required = Counter(f for f, flip in trace if flip)
    available = Counter(f for f, _ in trace)
    recorded = Counter(f for f, _ in rows)
    if not required <= recorded <= available:
        raise PerfAttributionError("SR_PERF_FRAMES and present trace do not match", "TRACE_INCOMPLETE")
    if any(required[f] < n < available[f] for f, n in recorded.items()):
        raise PerfAttributionError("ambiguous SR_PERF_FRAMES redraw at a shared VBlank", "CLOCK_AMBIGUOUS")

    # The CSV has no absolute origin. Carry the possible range of times for
    # the last frame, allowing half a microsecond of rounding per printed row.
    earliest, latest = 0, summary["wall_ns"]
    lower = elapsed = 0
    times: list[int] = []
    frames = iter(rows)
    start = 0
    for edge in [*edges, {"present_index": len(trace), "vblank": UINT32_MAX, "wall_ns": summary["wall_ns"]}]:
        stop = edge["present_index"]
        if not stop and edge.get("edge") == "begin" and trace[0][0] == edge["vblank"]:
            # A lost pre-edge first present would turn an in-window repeat into a flip.
            raise PerfAttributionError("ambiguous first present on the begin VBlank", "CLOCK_AMBIGUOUS")
        if ((stop and trace[stop - 1][0] > edge["vblank"])
                or (stop < len(trace) and trace[stop][0] < edge["vblank"])):
            raise PerfAttributionError("present VBlank contradicts a benchmark edge", "CLOCK_AMBIGUOUS")
        for f, flip in trace[start:stop]:
            if not flip and recorded[f] == required[f]:
                continue
            _, us = next(frames)
            elapsed += us
            if us:
                earliest += us * 1000 - 500
                latest += us * 1000 + 500
            earliest = max(earliest, lower)
            if earliest > latest:
                raise PerfAttributionError(
                    "SR_PERF_FRAMES wall times contradict the preceding edge", "CLOCK_AMBIGUOUS")
            # Each slice ends at its edge. Only the slice ending at "end" is inside the window.
            include = edge.get("edge") == "end" if game_window else flip
            if include:
                times.append(elapsed)
        if stop:  # Before the first present there is no frame clock to constrain.
            latest = min(latest, edge["wall_ns"])
        if earliest > latest:
            raise PerfAttributionError("SR_PERF_FRAMES wall times contradict the guarded run", "CLOCK_AMBIGUOUS")
        lower, start = edge["wall_ns"], stop
    return times


def _flip_baseline(scan: _Scan, path: Path, summary: dict[str, Any],
                   benchmark: dict[str, Any]) -> list[dict[str, Any]]:
    edges = [fields for tag, fields in scan.benchmarks if tag == "PERF_LOAD"]
    times = _flip_times(scan, path, summary, edges)
    results = []
    for window, begin, end in zip(benchmark["windows"], edges[::2], edges[1::2], strict=True):
        if window["clock_changes"] or window["automatic_loads"]:
            raise PerfAttributionError(
                "flip baseline requires normal pacing throughout the window", "CLOCK_AMBIGUOUS")
        flips = times[begin["flip_index"]:end["flip_index"]]
        intervals = sorted(b - a for a, b in pairwise(flips))
        if not intervals:
            raise PerfAttributionError(f"window {window['id']}: no complete interval between flips", "NO_INTERVAL")
        results.append({"id": window["id"], "flips": len(flips), "fps": len(flips) * 1e9 / window["wall_ns"],
                        "intervals": len(intervals), "median_ms": statistics.median(intervals) / 1000,
                        "p95_ms": intervals[(95 * len(intervals) - 1) // 100] / 1000})
    return results


def analyze(perf_path: Path, stderr_path: Path, evidence_path: Path | None = None, *,
            runtime: Path | None = None, route: Path | None = None,
            launcher: Path | None = None, flip_baseline: Path | None = None) -> dict[str, Any]:
    """Read one run and return the attribution as a JSON-ready dict."""
    document = load_summary(perf_path)
    summary = _summary_block(document)
    if flip_baseline is not None and evidence_path is None:
        raise PerfAttributionError("--flip-baseline requires --benchmark-evidence")
    scan = scan_log(stderr_path, trace_frames=flip_baseline is not None)
    if flip_baseline is not None and scan.cheats:
        raise PerfAttributionError("the run was started with cheats on", "CHEATS_ON")
    intervals = _interval_stats(scan.intervals)
    telemetry, cost = _cost_block(scan.perf_rows, scan.attrib_rows)
    telemetry["malformed_lines"] = scan.malformed_telemetry
    result: dict[str, Any] = {
        "schema": SCHEMA,
        "sources": {"perf": str(perf_path), "stderr": str(stderr_path)},
        "vblank_hz": VBLANK_HZ,
        "log": {"lines": scan.lines, "ignored_lines": scan.ignored},
        "presents": {
            "well_formed": scan.presents,
            "new_frames": scan.new_frames,
            "re_presents": scan.re_presents,
            "malformed_lines": scan.malformed_presents,
            "non_monotonic": scan.non_monotonic,
            "excluded_intervals": scan.excluded_intervals,
            "first_f": scan.first_f,
            "last_f": scan.last_f,
        },
        "vblank_intervals": intervals,
        "telemetry": telemetry,
        "cost_share": cost,
        "summary": summary,
    }
    result["warnings"] = _warnings(scan, telemetry, intervals)
    if scan.benchmarks or scan.benchmark_error or "benchmark" in document or evidence_path is not None:
        try:
            benchmark = _benchmark_windows(scan, document)
            if evidence_path is not None:
                if scan.malformed_presents or scan.malformed_telemetry or scan.non_monotonic or telemetry["unpaired_lines"]:
                    raise PerfAttributionError(
                        "measurement log contains malformed or incomplete telemetry", "TRACE_INCOMPLETE")
                captures = (stderr_path, flip_baseline) if flip_baseline is not None else None
                _require_benchmark_evidence(evidence_path, benchmark, runtime, route, launcher, captures=captures)
                if flip_baseline is not None:
                    result["flip_baseline"] = _flip_baseline(scan, flip_baseline, document, benchmark)
                    result["run_state"] = {**{name: sorted(values) for name, values in scan.run_state.items()},
                                           "ace": scan.ace}
            result["benchmark"] = benchmark
        except PerfAttributionError as exc:
            if evidence_path is not None:
                raise
            result["warnings"].append(f"benchmark refused: {exc}")
    return result


def diff_runs(perf_a: Path, stderr_a: Path, perf_b: Path, stderr_b: Path) -> dict[str, Any]:
    run_a = analyze(perf_a, stderr_a)
    run_b = analyze(perf_b, stderr_b)
    flat_a = _flatten(run_a)
    flat_b = _flatten(run_b)
    delta = {key: _delta(flat_a[key], flat_b[key]) for _, _, key, _ in METRICS}
    return {"schema": DIFF_SCHEMA, "a": run_a, "b": run_b, "delta": delta}


def _flatten(node: dict[str, Any], prefix: str = "") -> dict[str, Any]:
    flat: dict[str, Any] = {}
    for key, value in node.items():
        if isinstance(value, dict):
            flat.update(_flatten(value, f"{prefix}{key}."))
        else:
            flat[f"{prefix}{key}"] = value
    return flat


def _delta(before: Any, after: Any) -> Any:
    if before is None or after is None:
        return None
    return after - before


def _cell(value: Any, kind: str) -> str:
    if value is None:
        return "n/a"
    if kind == "count":
        return str(value)
    if kind == "percent":
        return f"{100.0 * value:.2f}%"
    if kind == "ms":
        return f"{value:.3f}"
    return f"{value:.2f}"


def _delta_cell(before: Any, after: Any, kind: str) -> str:
    delta = _delta(before, after)
    if delta is None:
        return "n/a"
    if kind == "count":
        return f"{delta:+d}"
    if kind == "percent":
        return f"{100.0 * delta:+.2f} pp"
    if kind == "ms":
        return f"{delta:+.3f}"
    return f"{delta:+.2f}"


def _table(header: list[str], rows: list[list[str]]) -> list[str]:
    lines = ["| " + " | ".join(header) + " |", "| " + " | ".join("---" for _ in header) + " |"]
    lines.extend("| " + " | ".join(row) + " |" for row in rows)
    return lines


def _sections() -> list[tuple[str, list[tuple[str, str, str]]]]:
    sections: dict[str, list[tuple[str, str, str]]] = {}
    for section, label, key, kind in METRICS:
        sections.setdefault(section, []).append((label, key, kind))
    return list(sections.items())


def _warning_lines(warnings: list[str]) -> list[str]:
    if not warnings:
        return []
    return ["", "## Warnings", ""] + [f"- {text}" for text in warnings]


def render_markdown(result: dict[str, Any]) -> str:
    flat = _flatten(result)
    lines = [
        "# SR_PERF present cadence and cost attribution",
        "",
        f"- Perf summary: `{result['sources']['perf']}`",
        f"- Stderr log: `{result['sources']['stderr']}`",
        f"- Vblank rate: {VBLANK_HZ} per second",
        "",
        "## Definitions",
        "",
    ]
    lines.extend(f"- {text}" for text in DEFINITIONS)
    for section, rows in _sections():
        lines.extend(["", f"## {section}", ""])
        lines.extend(_table(["Metric", "Value"],
                            [[label, _cell(flat[key], kind)] for label, key, kind in rows]))
    if "benchmark" in result:
        benchmark = result["benchmark"]
        keys = ("id", "begin_step", "end_step", "wall_ns", "guest_us", "vblank", *LOAD_COUNTERS)
        lines.extend(["", "## Measured route windows", ""])
        lines.extend(_table(list(keys), [[str(row[key]) for key in keys] for row in benchmark["windows"]]))
        if benchmark["mode"] == "ge.vertex_cache":
            arm_keys = ("id", "arm", "eligible", "hits")
            lines.extend(["", "## Software GE vertex cache arms", ""])
            lines.extend(_table(list(arm_keys), [[str(row["arm"][key]) for key in arm_keys]
                                                  for row in benchmark["windows"]]))
        if "guard" in benchmark:
            lines.extend(["", f"Benchmark guard: **{benchmark['guard']}**."])
    if "flip_baseline" in result:
        columns = ["id", "flips", "fps", "intervals", "median_ms", "p95_ms"]
        lines.extend(["", "## Guarded framebuffer flips", ""])
        lines.extend(_table(columns, [[str(row[key]) for key in columns] for row in result["flip_baseline"]]))
    lines.extend(_warning_lines(result["warnings"]))
    return "\n".join(lines)


def render_diff_markdown(result: dict[str, Any]) -> str:
    flat_a = _flatten(result["a"])
    flat_b = _flatten(result["b"])
    lines = [
        "# SR_PERF present cadence: run A against run B",
        "",
        f"- Run A perf summary: `{result['a']['sources']['perf']}`",
        f"- Run A stderr log: `{result['a']['sources']['stderr']}`",
        f"- Run B perf summary: `{result['b']['sources']['perf']}`",
        f"- Run B stderr log: `{result['b']['sources']['stderr']}`",
        f"- Vblank rate: {VBLANK_HZ} per second",
        "",
        "## Definitions",
        "",
    ]
    lines.extend(f"- {text}" for text in DEFINITIONS)
    for section, rows in _sections():
        lines.extend(["", f"## {section}", ""])
        lines.extend(_table(
            ["Metric", "A", "B", "B - A"],
            [[label, _cell(flat_a[key], kind), _cell(flat_b[key], kind),
              _delta_cell(flat_a[key], flat_b[key], kind)] for label, key, kind in rows],
        ))
    lines.extend(_warning_lines([f"run A: {text}" for text in result["a"]["warnings"]]
                                + [f"run B: {text}" for text in result["b"]["warnings"]]))
    return "\n".join(lines)


def _all_warnings(result: dict[str, Any]) -> list[str]:
    if "delta" in result:
        return ([f"run A: {text}" for text in result["a"]["warnings"]]
                + [f"run B: {text}" for text in result["b"]["warnings"]])
    return list(result["warnings"])


# ---------------------------------------------------------------------------------------------
# Release baseline: run each planned title and mode, then print the documented table row (#2750)
# ---------------------------------------------------------------------------------------------

BASELINE_COLUMNS = (
    "Release (commit)", "Game and disc", "Mode", "Route", "PC and settings", "Host load and cache",
    "Accepted runs", "Game FPS (framebuffer flips)", "Median interval per run (ms)",
    "p95 interval per run (ms)",
)
BASELINE_WARM = "warm (one unmeasured run first)"
BASELINE_SAMPLE_SECONDS = 5.0
MAX_OTHER_LOAD_PERCENT = 5.0
# Repeating the run cannot change these, so the arm stops at the first one.
BASELINE_FATAL = frozenset({"WRONG_BUILD", "WRONG_MODE", "WRONG_ROUTE", "CHEATS_ON", "RENDER_FALLBACK",
                            "SETTINGS_UNKNOWN", "INPUT_CHANGED"})
# The tool sets or withholds these itself. A plan that names one is refused.
BASELINE_OWNED_ENV = re.compile(
    r"SR_(PERF.*|CHEATS.*|PRESENT_TRACE|PADSCRIPT|USER_DATA_ROOT|SYSTEM_REGISTRY|FSDIR|NICKNAME|ROUTE_.*|EXPERIMENTAL_60HZ|NOVBPACE|DETERMINISTIC_.*|ACE"
    r"|ACE_LOAD_AUTO|RECORD|REPLAY|EXIT_AT_VBLANK|LOADSTATE|SAVESTATE_DIR|PAUSE_SCRIPT|VIDEO|HEADLESS_.*)",
    re.IGNORECASE)
# The only folders and files a run may share with another one: it reads them. SR_BOOT_PATH is a guest path.
BASELINE_INPUT_ENV = frozenset({"PSP_ISO", "PSP_VFPU_TABLES", "SR_BOOT_PATH", "SR_DATAROOT", "SR_FONTDIR",
                                "SR_LOOSE_CONTENT_ROOTS", "SR_MODULE_DIR", "SR_OSK_SCRIPT", "SR_TEX_REPLACE",
                                "SR_UI_ROOT"})
ENV_REGISTRY = Path(__file__).resolve().parent.parent / "src" / "rt" / "env_registry.h"


def _plan_fields(value: Any, where: str, required: dict[str, type], optional: dict[str, type]) -> dict[str, Any]:
    if (not isinstance(value, dict) or value.keys() - required.keys() - optional.keys()
            or required.keys() - value.keys()):
        raise PerfAttributionError(f"{where}: needs exactly {', '.join(required)}"
                                   + (f" and optionally {', '.join(optional)}" if optional else ""), "PLAN_INVALID")
    for key, kind in {**required, **optional}.items():
        if key in value and type(value[key]) is not kind:
            raise PerfAttributionError(f"{where}.{key}: expected {kind.__name__}", "PLAN_INVALID")
    return value


def _published_text(value: Any, where: str) -> str:
    """Text that goes into the public table: one short line that cannot break the row or hold a path."""
    if (not isinstance(value, str) or not 1 <= len(value.strip()) <= 160
            or re.search(r"[|\\<>{}\x00-\x1f]|\b[A-Za-z]:/|(?:^|[\s\"'(=,:])/\S", value)):
        raise PerfAttributionError(f"{where}: needs one short line of text without a path or table character",
                                   "PLAN_INVALID")
    return value.strip()


def load_baseline_plan(path: Path, candidate: str) -> dict[str, Any]:
    """Read the private plan and check every package and named input before anything is launched."""
    if re.fullmatch(r"[0-9a-f]{40}", candidate) is None:
        raise PerfAttributionError("--candidate: needs the full 40-digit commit", "PLAN_INVALID")
    try:
        plan = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError, RecursionError) as exc:
        raise PerfAttributionError(f"cannot read the baseline plan: {exc}", "PLAN_INVALID") from exc
    _plan_fields(plan, "plan", {"release": str, "runs": int, "arms": list}, {})
    text = json.dumps(plan, sort_keys=True)
    plan["release"] = _published_text(plan["release"], "plan.release")
    if not 1 <= plan["runs"] <= 20 or not plan["arms"]:
        raise PerfAttributionError("plan: needs 1 to 20 runs and at least one arm", "PLAN_INVALID")
    names: set[str] = set()
    for index, arm in enumerate(plan["arms"], 1):
        _load_arm(arm, f"plan.arms[{index}]", path.resolve().parent, candidate)
        if arm["name"] in names:
            raise PerfAttributionError(f"plan.arms[{index}]: the same disc and mode twice", "PLAN_INVALID")
        names.add(arm["name"])
    # A baseline is one plan with one set of inputs. Changing either starts another one.
    digest = hashlib.sha256(json.dumps([text, *(arm["inputs"] for arm in plan["arms"])]).encode()).hexdigest()
    plan["baseline"] = f"{candidate[:12]}-{digest[:12]}"
    return cast("dict[str, Any]", plan)


def _load_arm(arm: Any, where: str, base: Path, candidate: str, *, hook: str = "") -> None:
    _plan_fields(arm, where, {"game": str, "disc": str, "mode": str, "route": str, "package": str, "pad": str,
                              "arguments": list, "window": list, "exit_at_vblank": int, "env": dict,
                              "timeout_seconds": int},
                 {"timing_package": str, "ace": str, "seed": str})
    for key in ("game", "disc", "route"):
        arm[key] = _published_text(arm[key], f"{where}.{key}")
    timing, ace = arm.setdefault("timing_package", ""), arm.setdefault("ace", "off")
    if ((arm["mode"], bool(timing or hook)) not in (("Authentic", False), ("Ace", True))
            or (ace != "off" and arm["mode"] == "Authentic")):
        raise PerfAttributionError(f"{where}: mode is Authentic, or Ace with its timing_package", "PLAN_INVALID")
    if not re.fullmatch(r"[\w.+-]*", timing, re.ASCII) or not re.fullmatch(r"[\w.;=:+-]{1,512}", ace, re.ASCII):
        raise PerfAttributionError(f"{where}: timing_package is a package id and ace a launch line", "PLAN_INVALID")
    window = arm["window"]
    if len(window) != 2 or any(type(step) is not int for step in window) or not 1 <= window[0] < window[1] <= 4096:
        raise PerfAttributionError(f"{where}.window: needs the two route steps [begin, end]", "PLAN_INVALID")
    if (not all(isinstance(item, str) for item in (*arm["arguments"], *arm["env"].values()))
            or arm["timeout_seconds"] < 1 or not 1 <= arm["exit_at_vblank"] <= UINT32_MAX):
        raise PerfAttributionError(f"{where}: arguments and env hold text; timeout_seconds and exit_at_vblank are "
                                   "positive", "PLAN_INVALID")
    package = base / arm["package"]
    try:
        paths = set(re.findall(r'X\("(\w+)", "path"', ENV_REGISTRY.read_text(encoding="utf-8")))
    except OSError as exc:
        raise PerfAttributionError(f"cannot read the runtime's list of variables: {exc}", "PLAN_INVALID") from exc
    for key, value in {"SR_MEMSTICK": "", **arm["env"]}.items():
        own = re.fullmatch(r"\{run\}(?:[/\\](?!\.\.?(?:[/\\]|$))[^/\\{}]+)+", value) is not None
        if not own and (key == "SR_MEMSTICK" or (value and key not in BASELINE_INPUT_ENV
                                                 and (key in paths or _is_path(value)))):
            raise PerfAttributionError(f"{where}.env: {key} needs a place below {{run}}/, so that no run starts from "
                                       "what another one wrote", "PLAN_INVALID")
    for key, value in arm["env"].items():
        if BASELINE_OWNED_ENV.fullmatch(key) or not re.fullmatch(r"[A-Z][A-Z0-9_]*", key):
            raise PerfAttributionError(f"{where}.env: {key} is set by the baseline itself or is no variable name",
                                       "PLAN_INVALID")
        if value and not _is_path(value):
            _published_text(value, f"{where}.env.{key}")
    for value in (*arm["arguments"], *arm["env"].values()):
        named = value.replace("{package}", str(package))
        # A list of folders or a place inside the run's own folder cannot be checked here.
        listed = any(mark in named for mark in (";", "\t", "{run}"))
        if Path(named).is_absolute() and not listed and not Path(named).exists():
            raise PerfAttributionError(f"{where}: {value} does not exist", "PLAN_INVALID")
    pad = base / arm["pad"]
    seed = base / arm["seed"] if "seed" in arm else None
    if not pad.is_file() or (seed is not None and not seed.is_dir()):
        raise PerfAttributionError(f"{where}: the pad route or the seed folder is missing", "PLAN_INVALID")
    game, disc, executable = _candidate_package(package, candidate, where)
    if arm["game"] != game or re.sub(r"[^A-Z0-9.]+", "", arm["disc"].upper()) != disc.replace(" ", ""):
        raise PerfAttributionError(f"{where}: names {arm['game']}, {arm['disc']}; the package is {game}, {disc}",
                                   "WRONG_GAME")
    arm.update(package=package, pad=pad, seed=seed, disc=disc, executable=executable,
               name=re.sub(r"[^a-z0-9]+", "-", f"{disc} {arm['mode']} {timing}".lower()).strip("-"))
    arm["inputs"] = _arm_inputs(arm)


def _is_path(value: str) -> bool:
    """A folder or file, which the row leaves out. Every other value of the plan's env is published."""
    return any(mark in value for mark in "/\\{")


def _tree_sha256(folder: Path | None) -> str:
    state = hashlib.sha256()
    for path in sorted(folder.rglob("*")) if folder is not None else ():
        name = path.relative_to(cast("Path", folder)).as_posix()
        state.update(f"{name}\0{_file_sha256(path) if path.is_file() else 'folder'}\0".encode())
    return state.hexdigest()


def _arm_inputs(arm: dict[str, Any]) -> list[str]:
    """Digests of the package, the route and the starting state, taken again before each launch."""
    return [_package_sha256(arm["package"], arm["executable"]), _file_sha256(arm["pad"]), _tree_sha256(arm["seed"])]


def _package_sha256(package: Path, executable: Path) -> str:
    """Compare every file the package's build recorded, its image and modules included, and return one digest."""
    try:
        document = json.loads((package / "completion-manifest.json").read_text(encoding="utf-8"))
        recorded = {str(item["path"]): str(item["sha256"]) for item in document["artifacts"]}
    except (OSError, ValueError, RecursionError, KeyError, TypeError) as exc:
        raise PerfAttributionError(f"cannot read the package's build record: {exc}", "WRONG_BUILD") from exc
    needed = {"package.json", *(executable.relative_to(package).with_name(name).as_posix()
                                for name in (executable.name, f"{executable.stem}_image.bin"))}
    if needed - recorded.keys():
        raise PerfAttributionError(f"the package's build record lacks {', '.join(sorted(needed - recorded.keys()))}",
                                   "WRONG_BUILD")
    root = package.resolve()
    for name, digest in recorded.items():
        path = package / name
        if not path.resolve().is_relative_to(root) or not path.is_file() or _file_sha256(path) != digest:
            raise PerfAttributionError(f"{name} is not the file the package's build recorded", "WRONG_BUILD")
    return hashlib.sha256(json.dumps(recorded, sort_keys=True).encode()).hexdigest()


def _candidate_package(package: Path, candidate: str, where: str) -> tuple[str, str, Path]:
    """The package's game, disc and executable, only when the candidate's own installed player built it."""
    try:
        document = json.loads((package / "package.json").read_text(encoding="utf-8"))
        recorded = document["executable"]["sha256"]
        executable: Path = package / document["executable"]["path"]
        source = document["runtime"].get("source_commit") or {}
        built_from, origin = source.get("commit"), source.get("origin")
        game = str(document["title"]["display_name"])
        disc = document["title_input_identity"]["disc"]
        disc_id, version = str(disc["id"]), str(disc["disc_version"])
    except (OSError, ValueError, RecursionError, KeyError, TypeError, AttributeError) as exc:
        raise PerfAttributionError(f"{where}: cannot read the runtime package: {exc}", "WRONG_BUILD") from exc
    if built_from != candidate:
        raise PerfAttributionError(f"{where}: the package was built from {built_from}, not the candidate {candidate}",
                                   "WRONG_BUILD")
    if origin != "install-record":
        # A git checkout records its HEAD and says nothing about local changes.
        raise PerfAttributionError(f"{where}: build the package with the candidate's own installed player, not a "
                                   "source checkout", "WRONG_BUILD")
    if not executable.resolve().is_relative_to(package.resolve()) or _file_sha256(executable) != recorded:
        raise PerfAttributionError(f"{where}: the executable is not the one its package records", "WRONG_BUILD")
    return game, f"{disc_id} {version}", executable


def _registry(path: str, name: str) -> str:
    if sys.platform != "win32":
        return ""
    import winreg
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, path) as key:
            return str(winreg.QueryValueEx(key, name)[0]).strip()
    except OSError:
        return ""


def _host_facts(gpu: str) -> dict[str, str]:
    """The processor, Windows build, display mode and ``gpu``'s driver, empty where Windows gives none."""
    facts = dict.fromkeys(("cpu", "os", "driver", "display"), "")
    if sys.platform != "win32":
        return facts
    windows = sys.getwindowsversion()
    facts["cpu"] = _registry(r"HARDWARE\DESCRIPTION\System\CentralProcessor\0", "ProcessorNameString")
    facts["os"] = (f"Windows {11 if windows.build >= 22000 else windows.major} build {windows.build}."
                   + _registry(r"SOFTWARE\Microsoft\Windows NT\CurrentVersion", "UBR"))
    adapters = r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"
    for index in range(32):
        if gpu and _registry(rf"{adapters}\{index:04d}", "DriverDesc") == gpu:
            facts["driver"] = _registry(rf"{adapters}\{index:04d}", "DriverVersion")
            break
    mode = (ctypes.c_uint32 * 55)()  # DEVMODEW: dmSize in word 17, the size in 43 and 44, the refresh rate in 46.
    mode[17] = ctypes.sizeof(mode)
    if ctypes.WinDLL("user32").EnumDisplaySettingsW(None, ctypes.c_uint32(0xFFFFFFFF), ctypes.byref(mode)):
        facts["display"] = f"{mode[43]}x{mode[44]} at {mode[46]} Hz"
    return facts


def _host_cpu() -> tuple[float, float] | None:
    """(busy, total) processor time of the whole PC, or None where it cannot be read."""
    if sys.platform != "win32":
        return None
    idle, kernel, user = (ctypes.c_uint64() for _ in range(3))
    if not ctypes.WinDLL("kernel32").GetSystemTimes(ctypes.byref(idle), ctypes.byref(kernel), ctypes.byref(user)):
        return None
    total = kernel.value + user.value  # The kernel time includes the idle time.
    return (total - idle.value) / 1e7, total / 1e7


def _process_cpu(process: subprocess.Popen[bytes]) -> float | None:
    """Processor seconds the measured process has used."""
    if sys.platform != "win32":
        return None
    created, ended, kernel, user = (ctypes.c_uint64() for _ in range(4))
    handle = ctypes.c_void_p(int(process._handle))  # type: ignore[attr-defined]
    if not ctypes.WinDLL("kernel32").GetProcessTimes(handle, *map(ctypes.byref, (created, ended, kernel, user))):
        return None
    return (kernel.value + user.value) / 1e7


def _run_measured(command: list[str], cwd: Path, env: dict[str, str], timeout: int, logs: Path) -> dict[str, Any]:
    """Run once, sampling how much of the processor other programs used.

    A failed sample leaves a gap, and a gap in the window refuses the run.
    """
    # (from ns, to ns, seconds other programs used, seconds the whole PC had)
    samples: list[tuple[int, int, float, float]] = []
    with (logs / "stderr.log").open("wb") as log, (logs / "stdout.log").open("wb") as out:
        started = time.perf_counter_ns()
        process = subprocess.Popen(command, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=out, stderr=log)
        timed_out = running = True
        try:
            before, at = (_host_cpu(), _process_cpu(process)), 0
            while running and at <= timeout * 1_000_000_000:
                try:
                    process.wait(BASELINE_SAMPLE_SECONDS)
                    running = timed_out = False
                except subprocess.TimeoutExpired:
                    pass
                now, after = time.perf_counter_ns() - started, (_host_cpu(), _process_cpu(process))
                if before[0] and after[0] and before[1] is not None and after[1] is not None:
                    busy, total = (b - a for a, b in zip(before[0], after[0], strict=True))
                    sample = (at, now, busy - after[1] + before[1], total)
                    if samples and samples[-1][1] == at and now - at < BASELINE_SAMPLE_SECONDS * 5e8:
                        # The span up to the exit is too short to judge alone.
                        last = samples.pop()
                        sample = (last[0], now, last[2] + sample[2], last[3] + sample[3])
                    samples.append(sample)
                before, at = after, now
        finally:
            if process.poll() is None:
                process.kill()
            process.wait()
        elapsed = time.perf_counter_ns() - started
    return {"pid": process.pid, "exit_code": process.returncode, "timed_out": timed_out, "elapsed_ns": elapsed,
            "samples": [(at, to, max(0.0, 100 * used / total)) for at, to, used, total in samples if total > 0]}


def _host_observation(run: dict[str, Any], scan: _Scan) -> dict[str, Any]:
    """The quiet-host record: the busiest sample that touches the window, or unknown when a part has none."""
    edges = [fields["wall_ns"] for tag, fields in scan.benchmarks if tag == "PERF_LOAD"]
    result = {"state": "unknown", "basis": "the load of other programs was not measured for the whole window",
              "begin_wall_ns": 0, "end_wall_ns": run["elapsed_ns"]}
    if len(edges) != 2:
        return result
    # The perf clock starts shortly after the process does, so the window ends up to that much later here.
    begin, end = edges[0], min(edges[1] + int(BASELINE_SAMPLE_SECONDS * 1e9), run["elapsed_ns"])
    inside = [sample for sample in run["samples"] if sample[1] > begin and sample[0] < end]
    if (not inside or inside[0][0] > begin or inside[-1][1] < edges[1]
            or any(a[1] != b[0] for a, b in pairwise(inside))):
        return result
    load = max(sample[2] for sample in inside)
    return {**result, "state": "idle" if load <= MAX_OTHER_LOAD_PERCENT else "busy", "other_load_percent": load,
            "basis": f"other programs used up to {load:.2f}% of the processor in a sample of the window "
                     f"(limit {MAX_OTHER_LOAD_PERCENT:g}%)"}


def _exit_text(evidence: dict[str, Any]) -> str:
    return "was stopped at the time limit" if evidence.get("timed_out") else f"exited with {evidence.get('exit_code')}"


def _capture(arm: dict[str, Any], candidate: str, folder: Path, run_id: str, cache: str) -> None:
    """Launch the arm once in ``folder``, a copy of its seed, and record the run's evidence beside its captures."""
    places = {"{run}": str(folder), "{package}": str(arm["package"].resolve())}

    def place(text: str) -> str:
        for key, value in places.items():
            text = text.replace(key, value)
        return text

    env = {key: value for key, value in os.environ.items() if not key.upper().startswith(("SR_", "NK_"))}
    env.update({key: place(value) for key, value in arm["env"].items()})
    env.update({
        "SR_PERF": "1", "SR_PRESENT_TRACE": "1", "SR_PERF_JSON": str(folder / "perf.json"),
        "SR_PERF_FRAMES": str(folder / "frames.csv"), "SR_PERF_RUN_ID": run_id,
        "SR_PERF_WINDOWS": "{}-{}".format(*arm["window"]), "SR_PADSCRIPT": str(arm["pad"].resolve()),
        # A finished route leaves the game running. This ends the run with its summary written.
        "SR_EXIT_AT_VBLANK": str(arm["exit_at_vblank"]),
        "SR_USER_DATA_ROOT": str(folder / "user-data"), "SR_FSDIR": str(folder / "fs"),
        "SR_SYSTEM_REGISTRY": str(folder / "registry" / "system.json"),
        "SR_NOVBPACE": "0", "SR_EXPERIMENTAL_60HZ": "1" if arm["timing_package"] else "0", "SR_ACE": arm["ace"],
    })
    command = [str(arm["executable"].resolve()), *map(place, arm["arguments"])]
    try:
        # The player starts a package in its own folder, where the runtime finds its fonts and tables.
        run = _run_measured(command, arm["package"].resolve(), env, arm["timeout_seconds"], folder)
        scan = scan_log(folder / "stderr.log")
    except OSError as exc:
        raise PerfAttributionError(f"cannot start the runtime: {exc}", "RUN_FAILED") from exc

    def recorded(name: str) -> str:
        values = scan.run_state[name]
        return next(iter(values)) if len(values) == 1 else "unknown"

    frames = folder / "frames.csv"
    host = _host_facts(recorded("gpu"))
    evidence = {
        "run_id": run_id, "operator_source_commit": candidate,
        "exit_code": run["exit_code"], "timed_out": run["timed_out"], "windows": [arm["window"]],
        "launch": {"mode": "direct", "runtime_pid": run["pid"]},
        "cpu": host["cpu"], "gpu": recorded("gpu"), "os": host["os"], "vsync": recorded("present_mode"),
        "renderer": recorded("render_path"), "cache_state": cache, "driver": host["driver"], "display": host["display"],
        "environment": {key: value for key, value in sorted(arm["env"].items()) if not _is_path(value)},
        "host_observation": _host_observation(run, scan),
        "present_trace_sha256": _file_sha256(folder / "stderr.log"),
        "perf_frames_sha256": _file_sha256(frames) if frames.is_file() else None,
    }
    (folder / "evidence.json").write_text(json.dumps(evidence, indent=2), encoding="utf-8")


def _load_evidence(folder: Path, run_id: str) -> dict[str, Any]:
    """The evidence of a run that ended by itself, or a named refusal."""
    try:
        evidence = json.loads((folder / "evidence.json").read_text(encoding="utf-8"))
        recorded = evidence["run_id"]
    except (OSError, ValueError, RecursionError, KeyError, TypeError) as exc:
        raise PerfAttributionError("the capture is missing or was not finished", "RUN_FAILED") from exc
    if recorded != run_id:
        raise PerfAttributionError("the folder holds another run than the one launched there", "CAPTURE_CHANGED")
    if evidence.get("exit_code") != 0 or evidence.get("timed_out") is not False:
        raise PerfAttributionError(f"the runtime {_exit_text(evidence)}", "RUN_FAILED")
    return cast("dict[str, Any]", evidence)


def _check_warm_up(folder: Path, run_id: str) -> None:
    """Accept an unmeasured run only when it saw what the measured ones will, or refuse it by name."""
    _load_evidence(folder, run_id)
    scan = scan_log(folder / "stderr.log")
    if not scan.route_done_count:
        raise PerfAttributionError("the warm-up run ended before its route did (no ROUTE_OK)", "ROUTE_FAILED")
    if [fields["edge"] for tag, fields in scan.benchmarks if tag == "PERF_LOAD"] != ["begin", "end"]:
        raise PerfAttributionError("the warm-up run did not pass both edges of the window", "TRACE_INCOMPLETE")


def measure_baseline_run(arm: dict[str, Any], candidate: str, folder: Path, run_id: str) -> dict[str, Any]:
    """The guarded numbers and recorded settings of one captured run, or a named refusal."""
    evidence = _load_evidence(folder, run_id)
    if evidence.get("operator_source_commit") != candidate:
        raise PerfAttributionError("the run measured another commit", "WRONG_BUILD")
    try:
        result = analyze(folder / "perf.json", folder / "stderr.log", folder / "evidence.json",
                         runtime=arm["executable"], route=arm["pad"], flip_baseline=folder / "frames.csv")
    except PerfAttributionError as exc:
        if exc.code == "HOST_NOT_IDLE":
            raise PerfAttributionError(str(evidence["host_observation"]["basis"]), exc.code) from exc
        raise
    state = result["run_state"]
    if (state["timing_package"] != ([arm["timing_package"]] if arm["timing_package"] else [])
            or state["ace"] != arm["ace"] or state["ace_unavailable"]):
        raise PerfAttributionError(
            f"planned {arm['mode']}, timing package {arm['timing_package'] or 'off'}, Ace line {arm['ace']}; the run "
            f"recorded timing package {', '.join(state['timing_package']) or 'off'}, Ace line {state['ace']}, "
            f"unavailable: {', '.join(state['ace_unavailable']) or 'none'}", "WRONG_MODE")
    path = re.fullmatch(r"presenter=vulkan ge=(\S+) fallback=none", evidence["renderer"])
    if path is None:
        raise PerfAttributionError(f"not the planned renderer: {evidence['renderer']}", "RENDER_FALLBACK")
    if path[1] == "gpu" and state["pipeline_cache"] != ["loaded"]:
        raise PerfAttributionError(f"pipeline cache: {', '.join(state['pipeline_cache']) or 'not reported'}; a measured "
                                   "run starts with the one the earlier run saved", "CACHE_COLD")
    # A setting that changed during the run, or that Windows or the log does not give, cannot be published.
    changed = [name for name in ("gpu", "picture", "present_mode", "scale") if len(state[name]) > 1]
    if changed or state["fullscreen_change"]:
        raise PerfAttributionError(f"changed during the run: {', '.join(changed) or 'full screen'}", "SETTINGS_CHANGED")
    missing = [name for name in ("gpu", "picture", "present_mode") if not state[name]]
    missing += [name for name in ("cpu", "os", "driver", "display") if not evidence.get(name)]
    if missing:
        raise PerfAttributionError(f"not recorded: {', '.join(missing)}", "SETTINGS_UNKNOWN")
    settings = "; ".join([
        evidence["cpu"], state["gpu"][0], f"driver {evidence['driver']}", evidence["os"],
        f"primary display {evidence['display']}", f"window {state['picture'][0]}",
        f"renderer {path[1]} at {(state['scale'] or ['1x'])[0]}", "present mode " + state["present_mode"][0].replace(" (VSync", ", VSync requested"),
        *(f"{key}={value}" for key, value in evidence["environment"].items())])
    return {**result["flip_baseline"][0], "run": folder.name, "ace": state["ace"],
            "settings": settings.replace("|", "/"), "cache": evidence["cache_state"],
            "other_load_percent": evidence["host_observation"]["other_load_percent"]}


def _read_launches(out: Path) -> list[dict[str, str]]:
    path = out / "launches.jsonl"
    try:
        lines = path.read_text(encoding="utf-8").splitlines() if path.exists() else []
        rows = [{key: str(row[key]) for key in ("candidate", "baseline", "arm", "run", "run_id")}
                for row in map(json.loads, lines)]
    except (ValueError, KeyError, TypeError) as exc:
        raise PerfAttributionError(f"{path.name} is damaged, so the runs cannot be counted", "CAPTURE_CHANGED") from exc
    known = {(row["baseline"], row["arm"], row["run"]) for row in rows}
    for folder in sorted(out.glob("*/*/*-[0-9][0-9]")):
        if folder.is_dir() and folder.relative_to(out).parts not in known:
            raise PerfAttributionError(f"{folder.relative_to(out).as_posix()} is not in {path.name}, so the runs cannot "
                                       "be counted: restore the record, or keep these captures elsewhere",
                                       "CAPTURE_CHANGED")
    return rows


def _launch(arm: dict[str, Any], plan: dict[str, Any], candidate: str, out: Path, run: str,
            cache: str) -> dict[str, str]:
    """Start one run and record it in launches.jsonl first, so it counts whatever becomes of it."""
    if _arm_inputs(arm) != arm["inputs"]:
        raise PerfAttributionError("the package, the route or the seed folder changed since the job started",
                                   "INPUT_CHANGED")
    folder = out / plan["baseline"] / arm["name"] / run
    entry = {"candidate": candidate, "baseline": plan["baseline"], "arm": arm["name"], "run": run,
             "run_id": f"baseline-{secrets.token_hex(16)}"}
    with (out / "launches.jsonl").open("a", encoding="utf-8") as log:
        log.write(json.dumps(entry) + "\n")
    folder.mkdir(parents=True)
    if arm["seed"] is not None:
        shutil.copytree(arm["seed"], folder, dirs_exist_ok=True)
    if _tree_sha256(folder) != arm["inputs"][2]:
        raise PerfAttributionError("the run's folder is not a copy of the seed, so it was not started",
                                   "INPUT_CHANGED")
    # The renderer's pipeline cache is the one thing an arm's runs hand on (src/rt/gpu_sdl3vk/pipeline_cache.h).
    own, shared = folder / "user-data" / "cache" / "gegpu", folder.parent / "pipeline-cache"
    own.mkdir(parents=True, exist_ok=True)
    if shared.is_dir():
        shutil.copytree(shared, own, dirs_exist_ok=True)
    _capture(arm, candidate, folder, entry["run_id"], cache)
    shutil.copytree(own, shared, dirs_exist_ok=True)
    return entry


def _measure_arm(arm: dict[str, Any], plan: dict[str, Any], candidate: str, out: Path) -> dict[str, Any]:
    """Collect the planned number of accepted runs, in at most twice as many attempts.

    A finished job's runs are read again from launches.jsonl. Every one of them counts.
    """
    accepted: list[dict[str, Any]] = []
    refused: list[dict[str, str]] = []
    launches = [row for row in _read_launches(out) if row["candidate"] == candidate and row["arm"] == arm["name"]]
    saved = [row for row in launches if row["baseline"] == plan["baseline"]]
    counts = Counter(row["run"].partition("-")[0] for row in saved)
    warm = False
    while len(accepted) < plan["runs"] and (saved or len(accepted) + len(refused) < 2 * plan["runs"]):
        run = saved[0]["run"] if saved else ""
        try:
            if saved:
                entry = saved.pop(0)
            else:
                # The driver's and the runtime's caches see the route once before anything is measured.
                kind, cache = ("run", BASELINE_WARM) if warm else ("warmup", "not measured")
                counts[kind] += 1
                run = f"{kind}-{counts[kind]:02d}"
                entry = _launch(arm, plan, candidate, out, run, cache)
            folder = out / plan["baseline"] / arm["name"] / run
            if run.startswith("warmup"):
                _check_warm_up(folder, entry["run_id"])
                warm = not saved and entry not in launches
                continue
            row = measure_baseline_run(arm, candidate, folder, entry["run_id"])
            if any(row[key] != other[key] for other in accepted for key in ("settings", "cache")):
                raise PerfAttributionError(f"other settings than the accepted runs: {row['settings']}",
                                           "NOT_COMPARABLE")
            accepted.append(row)
            print(f"{arm['name']} {run}: accepted", file=sys.stderr)
        except (PerfAttributionError, PerfSummaryError) as exc:
            code = getattr(exc, "code", "TRACE_INCOMPLETE")
            refused.append({"run": run, "code": code, "reason": str(exc)})
            print(f"{arm['name']} {run}: refused {code}: {exc}", file=sys.stderr)
            if code in BASELINE_FATAL:
                break
    others = sum(row["baseline"] != plan["baseline"] and row["run"].startswith("run") for row in launches)
    return {"arm": arm["name"], "accepted": accepted, "refused": refused, "runs_under_other_plans": others}


def baseline_row(plan: dict[str, Any], arm: dict[str, Any], measured: dict[str, Any], candidate: str) -> list[str]:
    runs = measured["accepted"]
    mode = f"Ace, `{arm['timing_package']}`, line `{runs[0]['ace']}`" if arm["timing_package"] else "Authentic"
    others = measured["runs_under_other_plans"]
    return [
        f"{plan['release']} (`{candidate[:12]}`)", f"{arm['game']}, {arm['disc']}", mode, arm["route"],
        runs[0]["settings"],
        f"other programs up to {max(run['other_load_percent'] for run in runs):.1f}% of the CPU; {runs[0]['cache']}",
        f"{len(runs)} accepted, {len(measured['refused'])} refused"
        + (f"; {others} more under another plan" if others else ""), _fps_range(runs),
        ", ".join(f"{run['median_ms']:.2f}" for run in runs), ", ".join(f"{run['p95_ms']:.2f}" for run in runs),
    ]


def _fps_range(runs: list[dict[str, Any]]) -> str:
    low, high = (f"{pick(run['fps'] for run in runs):.2f}" for pick in (min, max))
    return low if low == high else f"{low} to {high}"


def release_baseline(plan_path: Path, candidate: str, out: Path | None) -> int:
    """0 when every arm has its row, 1 when one is still pending. Without ``out`` only the inputs are checked."""
    plan = load_baseline_plan(plan_path, candidate)
    if out is None:
        print(f"plan ready: {len(plan['arms'])} arm(s), {plan['runs']} accepted run(s) each; nothing was launched")
        return 0
    out = out.resolve()
    if inside_tracked_checkout(out):
        raise PerfAttributionError("--baseline-out: captures are private, so choose a folder outside a checkout",
                                   "PLAN_INVALID")
    folder = out / plan["baseline"]
    folder.mkdir(parents=True, exist_ok=True)
    print(f"baseline {plan['baseline']}", file=sys.stderr)
    results = [_measure_arm(arm, plan, candidate, out) for arm in plan["arms"]]
    done = [(arm, result) for arm, result in zip(plan["arms"], results, strict=True)
            if len(result["accepted"]) == plan["runs"]]
    lines: list[str] = []
    if done:
        lines = _table(list(BASELINE_COLUMNS), [baseline_row(plan, arm, result, candidate) for arm, result in done])
        lines += ["", "Release notes:", ""]
        lines += [f"- {arm['game']}, {arm['mode']}: {_fps_range(result['accepted'])} game FPS over {plan['runs']} "
                  f"run{'s' if plan['runs'] > 1 else ''} ([route, PC, settings and method]"
                  "(COMPATIBILITY.md#release-performance-baselines))."
                  for arm, result in done]
        print("\n".join(lines))
    (folder / "baseline.json").write_text(json.dumps({"candidate": candidate, "arms": results}, indent=2),
                                          encoding="utf-8")
    (folder / "baseline.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    for result in results:
        if len(result["accepted"]) != plan["runs"]:
            print(f"pending: {result['arm']}: {len(result['accepted'])} of {plan['runs']} runs accepted, "
                  f"{len(result['refused'])} refused, so no row", file=sys.stderr)
    return 0 if len(done) == len(results) else 1


def _game_rates(times: list[int]) -> dict[str, float]:
    intervals = sorted(b - a for a, b in pairwise(times))
    if not intervals:
        raise PerfAttributionError("no complete game frame interval", "NO_INTERVAL")
    slow = intervals[-math.ceil(len(intervals) / 100):]
    return {"intervals": len(intervals), "median_fps": 1e6 / statistics.median(intervals),
            "low_1pct_fps": 1e6 * len(slow) / sum(slow), "longest_ms": intervals[-1] / 1000}


def _ace_parts(path: Path, line: str, scan: _Scan, run: dict[str, Any], unchecked: list[str],
               failures: list[str]) -> None:
    """Use the settled report. Only the requested line knows the fixed shape."""
    if line == "off":
        return
    requested = dict(field.split("=", 1) for field in line.split(";")[1:])
    try:
        report = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError, RecursionError):
        report = None
    if (not isinstance(report, dict) or report.get("schema") != 1 or report.get("spec") != line
            or not isinstance(report.get("effective"), dict) or not isinstance(report.get("unavailable"), dict)):
        unchecked.append("Ace.report")
        report = {"effective": {}, "unavailable": {}}
    parts = run["parts"] = report["effective"].copy()
    run["unavailable"] = report["unavailable"]
    unchecked.extend(report["unavailable"])
    unchecked.extend(scan.run_state["ace_unavailable"])
    for key, value in requested.items():
        if key in ("tier", "wideshape") or value in ("0", "off"):
            continue
        # Optional parts are top-level fields. Three keep their counters beside the setting.
        field = "load_auto" if key == "load" and value == "auto" else key
        actual = parts.get(key, report.get(field))
        if isinstance(actual, dict):
            actual = actual.get({"stick": "counts", "pad": "late", "peak": "on"}.get(key, ""))
        if key == "stick" and key in report["unavailable"]:
            actual = False  # The report keeps the requested count even when no stick moved.
        parts[key] = actual
        if actual is not True and str(actual) != value:
            unchecked.append(key)
    if requested.get("wide") == "fill":
        if parts.get("wide") == "fill":
            run["shape"] = requested.get("wideshape", "adaptive")
        if scan.fill is None:
            unchecked.append("wide")
        else:
            run["fill_pictures"], run["black_wings"] = scan.fill
            if scan.fill[0] <= scan.fill[1]:
                failures.append("wide")
    if requested.get("cull") == "on":
        run["cull_untracked"] = report.get("cull_untracked")
        if run["cull_untracked"] != 0:
            unchecked.append("cull")


def _ace_samples(path: Path, labels: list[str], first: int, last: int) -> dict[str, list[float]]:
    """Keep only complete series in this window. A pointer read can leave an empty cell."""
    try:
        from enhancement_package import load_sample_rows
    except ModuleNotFoundError:
        from tools.enhancement_package import load_sample_rows
    series: dict[str, list[float]] = {key: [] for key in labels}
    try:
        previous = None
        for row in load_sample_rows(path, ()):
            if row == previous:
                continue
            vblank = int(row["vblank"])
            if previous and vblank <= int(previous["vblank"]):
                return {}
            previous = row
            if first <= vblank <= last:
                for key in labels:
                    try:
                        value = float(row.get(key, ""))
                    except ValueError:
                        continue
                    if math.isfinite(value):
                        series[key].append(value)
    except ValueError:
        return {}
    return {key: values for key, values in series.items() if len(values) == last - first + 1 and last > first}


def _ace_run(arm: dict[str, Any], folder: Path, run_id: str, labels: list[str], result: dict[str, Any]
             ) -> dict[str, list[float]]:
    mode = arm["mode"]
    run = result[mode]
    unchecked, failures = result["unchecked"], result["failures"]
    scan = scan_log(folder / "stderr.log", trace_frames=True)
    unchecked.extend(scan.site_notes)
    if mode == "Ace":
        _ace_parts(folder.parent / "ace.json", arm["ace"], scan, run, unchecked, failures)
    run["underruns"] = scan.underruns
    if scan.underruns is None:
        unchecked.append(f"{mode}.underruns")
    elif scan.underruns:
        failures.append(f"{mode}.underruns")
    evidence = _load_evidence(folder, run_id)
    run["gpu"] = evidence["gpu"]
    run["window"] = sorted(scan.run_state["picture"])
    run["timing_package"] = sorted(scan.run_state["timing_package"])
    run["spec"] = scan.ace
    if run["timing_package"] != ([arm["timing_package"]] if arm["timing_package"] else []) or scan.ace != arm["ace"]:
        raise PerfAttributionError("launch stamps differ from the plan", "WRONG_MODE")
    if scan.cheats:
        raise PerfAttributionError("cheats were on", "CHEATS_ON")
    summary = load_summary(folder / "perf.json")
    bench = _benchmark_windows(scan, summary)
    if (bench["run_id"] != run_id or bench["runtime_pid"] != evidence["launch"]["runtime_pid"]
            or bench["runtime_sha256"] != _file_sha256(arm["executable"])):
        raise PerfAttributionError("wrong runtime or process", "WRONG_BUILD")
    window = bench["windows"][0]
    if (bench["route_sha256"] != arm["inputs"][1] or len(bench["windows"]) != 1
            or [window["begin_step"], window["end_step"]] != arm["window"]):
        raise PerfAttributionError("different route or steps", "WRONG_ROUTE")
    if window["paused"] or not window["paced"] or window["clock_changes"] or window["automatic_loads"]:
        raise PerfAttributionError("route did not stay paced", "CLOCK_AMBIGUOUS")
    edges = [fields for tag, fields in scan.benchmarks if tag == "PERF_LOAD"]
    run["wall_ns"] = window["wall_ns"]
    try:
        if scan.malformed_presents or scan.non_monotonic:
            raise PerfAttributionError("bad present trace", "TRACE_INCOMPLETE")
        times = _flip_times(scan, folder / "frames.csv", summary, edges, game_window=True)
        run.update(_game_rates(times))
    except PerfAttributionError as exc:
        unchecked.append(f"{mode}.fps")
        failures.append(f"{mode}.{exc.code}")
    return _ace_samples(folder.parent / "samples.csv", labels, edges[0]["vblank"], edges[1]["vblank"]) if labels else {}


def _compare_ace(result: dict[str, Any], labels: list[str], tolerance: int,
                 stock: dict[str, list[float]], ace: dict[str, list[float]]) -> None:
    unchecked, failures = result["unchecked"], result["failures"]
    logic = result["logic"] = {}
    for key in labels:
        if key == "clock":
            continue
        if key not in stock or key not in ace:
            unchecked.append(key)
        else:
            logic[key] = stock[key] == ace[key]
            if not logic[key]:
                failures.append(key)
    if not set(labels) - {"clock"}:
        unchecked.append("logic")
    for mode, data in (("Authentic", stock), ("Ace", ace)):
        clock = data.get("clock")
        if not clock or clock[-1] <= clock[0] or any(a > b for a, b in pairwise(clock)):
            unchecked.append("speed")
            return
        result[mode]["clock_per_second"] = (clock[-1] - clock[0]) * 1e9 / result[mode]["wall_ns"]
    ratio = result["Ace"]["clock_per_second"] / result["Authentic"]["clock_per_second"]
    same = 1 - tolerance / 100 <= ratio <= 1 + tolerance / 100
    result["speed"] = {"ratio": ratio, "tolerance_pct": tolerance, "same": same}
    if not same:
        failures.append("speed")


def ace_test(path: Path, candidate: str, out: Path) -> int:
    """Run one build twice from the same seed. Only the comparison leaves the temporary folder."""
    plan = _plan_fields(json.loads(path.read_text(encoding="utf-8")), "plan", {"arm": dict},
                        {"samples": dict, "speed_tolerance_pct": int, "hook_package": str})
    arm = plan["arm"]
    hook = plan.get("hook_package", "")
    _load_arm(arm, "arm", path.resolve().parent, candidate, hook=hook)
    if arm["mode"] != "Ace" or not (arm["ace"].startswith("v1;tier=ace;") or arm["ace"] == "off" and not hook):
        raise PerfAttributionError("give one Ace arm with its canonical line or off", "PLAN_INVALID")
    package = json.loads((arm["package"] / "package.json").read_text(encoding="utf-8"))
    # nk_title_manifest.c records a lone hook as the main package, a second one beside timing.
    try:
        options = package["cache"]["codegen_options"]
    except (KeyError, TypeError):
        options = None
    timing = arm["timing_package"]
    if (not isinstance(options, dict) or options.get("enhancement_package_id") != (timing or hook)
            or options.get("code_hook_package_id", "") != (hook if timing else "")):
        raise PerfAttributionError("the build records another Ace package", "WRONG_BUILD")
    if {"SR_ACE_REPORT", "SR_AUDIOSTAT", "SR_SAMPLE_SPEC", "SR_SAMPLE_OUT"} & arm["env"].keys():
        raise PerfAttributionError("the Ace test sets its own sample, audio and report variables", "PLAN_INVALID")
    samples, tolerance = plan.get("samples", {}), plan.get("speed_tolerance_pct", 0)
    for key, spec in samples.items():
        if (not re.fullmatch(r"[a-zA-Z0-9_.]{1,47}", key) or key == "vblank" or not isinstance(spec, str)
                or not re.fullmatch(r"(?:[us](?:8|16|32)|f32)(?: (?:0[xX][\da-fA-F]+|\d+)){1,7}", spec)):
            raise PerfAttributionError(f"invalid sample {key}", "PLAN_INVALID")
    if not 0 <= tolerance < 100 or len(samples) > 32:
        raise PerfAttributionError("use 0 to 99 percent and at most 32 samples", "PLAN_INVALID")
    if inside_tracked_checkout(out) or out.exists():
        raise PerfAttributionError("choose a new private result file", "PLAN_INVALID")
    out.parent.mkdir(parents=True, exist_ok=True)
    result: dict[str, Any] = {
        "schema": "nakagawa-ace-test-v1", "date": datetime.now(timezone.utc).isoformat(),
        "commit": candidate, "device": f"{platform.system()} {platform.release()} {platform.machine()}",
        "game": arm["game"], "disc": arm["disc"], "route": arm["route"], "route_sha256": arm["inputs"][1],
        "package": timing or hook, "package_sha256": options.get("enhancement_package_sha256"),
        "hook_package": hook, "hook_sha256": options.get("code_hook_package_sha256" if timing
                                                       else "enhancement_package_sha256"),
        "spec": arm["ace"], "unchecked": [], "failures": [],
    }
    captures = []
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp)
        for mode in ("Authentic", "Ace"):
            result[mode] = {}
            current: dict[str, Any] = dict(arm, mode=mode, name=mode, env=arm["env"].copy())
            if mode == "Authentic":
                current.update(ace="off", timing_package="")
            # Keep reports separate from any files brought in with the starting save.
            folder = root / "pair" / mode
            folder.mkdir(parents=True)
            env = current["env"]
            env.update(SR_AUDIOSTAT="1", SR_ACE_REPORT=str(folder / "ace.json"))
            if samples:
                spec_path = folder / "samples.txt"
                spec_path.write_text("".join(f"{key} {spec}\n" for key, spec in samples.items()), encoding="ascii")
                env.update(SR_SAMPLE_SPEC=str(spec_path), SR_SAMPLE_OUT=str(folder / "samples.csv"))
            try:
                entry = _launch(current, {"baseline": "pair"}, candidate, root, "capture", "fresh")
                captures.append(_ace_run(current, folder / "capture", entry["run_id"], list(samples), result))
            except (OSError, ValueError) as exc:
                code = exc.code if isinstance(exc, PerfAttributionError) else "CAPTURE_FAILED"
                result["failures"].append(f"{mode}.{code}")
                result["unchecked"].append(f"{mode}.fps")
                if "underruns" not in result[mode]:
                    result["unchecked"].append(f"{mode}.underruns")
                if mode == "Ace" and "parts" not in result[mode]:
                    result["unchecked"].append("Ace.report")
                captures.append({})
    _compare_ace(result, list(samples), tolerance, *captures)
    result["unchecked"] = sorted(set(result["unchecked"]))
    result["status"] = "FAIL" if result["failures"] else "INCOMPLETE" if result["unchecked"] else "PASS"
    with out.open("x", encoding="utf-8") as file:
        json.dump(result, file, indent=2, allow_nan=False)
        file.write("\n")
    return {"PASS": 0, "FAIL": 1, "INCOMPLETE": 2}[result["status"]]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Present cadence and cost attribution for one SR_PERF run, or a diff of two runs")
    parser.add_argument("--perf", type=Path, help="perf summary JSON written through SR_PERF_JSON")
    parser.add_argument("--stderr", type=Path,
                        help="stderr log of the same run, captured with SR_PERF=1 and SR_PRESENT_TRACE=1")
    parser.add_argument("--diff", nargs=4, type=Path, metavar=("PERF_A", "STDERR_A", "PERF_B", "STDERR_B"),
                        help="compare run A with run B")
    parser.add_argument("--benchmark-evidence", type=Path,
                        help="require a valid route benchmark and a local host and route evidence JSON")
    parser.add_argument("--benchmark-runtime", type=Path,
                        help="expected measured runtime executable for strict benchmark validation")
    parser.add_argument("--benchmark-route", type=Path,
                        help="expected exact bytes of the loaded route for strict benchmark validation")
    parser.add_argument("--benchmark-launcher", type=Path,
                        help="expected parent executable for launcher-started benchmarks")
    parser.add_argument("--flip-baseline", type=Path, metavar="FRAMES.csv",
                        help="compute guarded flip FPS and intervals from the same run's SR_PERF_FRAMES CSV")
    parser.add_argument("--release-baseline", type=Path, metavar="PLAN.json",
                        help="run the planned release baseline and print its table rows")
    parser.add_argument("--candidate", metavar="COMMIT", help="full commit of the frozen release candidate")
    parser.add_argument("--ace-test", type=Path, metavar="PLAN.json", help="compare Authentic and Ace on one route")
    parser.add_argument("--result", type=Path, help="new private JSON file for --ace-test")
    parser.add_argument("--baseline-out", type=Path, metavar="FOLDER",
                        help="private folder for the captures; without it the plan is checked and nothing is launched")
    parser.add_argument("--format", choices=("markdown", "json"), default="markdown")
    args = parser.parse_args(argv)
    if args.ace_test is not None or args.result is not None:
        if (not args.ace_test or not args.result or not re.fullmatch("[0-9a-f]{40}", args.candidate or "")
                or any((args.release_baseline, args.baseline_out, args.diff, args.perf, args.stderr,
                        args.benchmark_evidence, args.benchmark_runtime, args.benchmark_route,
                        args.benchmark_launcher, args.flip_baseline))):
            parser.error("--ace-test takes only --candidate COMMIT and --result FILE")
        try:
            return ace_test(args.ace_test, args.candidate, args.result)
        except (OSError, ValueError, RecursionError) as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 2
    if args.release_baseline is not None:
        if args.candidate is None or any(value is not None for value in (args.perf, args.stderr, args.diff,
                                                                         args.benchmark_evidence, args.flip_baseline)):
            parser.error("--release-baseline needs --candidate and takes no single-run input")
        try:
            return release_baseline(args.release_baseline, args.candidate, args.baseline_out)
        except PerfAttributionError as exc:
            print(f"error: {exc.code}: {exc}", file=sys.stderr)
            return 2
        except OSError as exc:
            print(f"error: OUTPUT_FAILED: {exc}", file=sys.stderr)
            return 2
        except KeyboardInterrupt:
            print("stopped: the interrupted run counts as refused; start the same command again to continue",
                  file=sys.stderr)
            return 130
    if args.candidate is not None or args.baseline_out is not None:
        parser.error("--candidate and --baseline-out need --release-baseline")
    if args.diff is not None:
        if any(value is not None for value in (args.perf, args.stderr, args.benchmark_evidence,
                                               args.benchmark_runtime, args.benchmark_route,
                                               args.benchmark_launcher, args.flip_baseline)):
            parser.error("--diff takes four paths and cannot be combined with a single-run input")
    elif args.perf is None or args.stderr is None:
        parser.error("--perf and --stderr are both required unless --diff is given")
    if args.benchmark_evidence is None and any(value is not None for value in (
            args.benchmark_runtime, args.benchmark_route, args.benchmark_launcher)):
        parser.error("benchmark executable and route inputs require --benchmark-evidence")
    try:
        if args.diff is not None:
            result = diff_runs(args.diff[0], args.diff[1], args.diff[2], args.diff[3])
        else:
            assert args.perf is not None and args.stderr is not None  # parser.error above exits otherwise
            result = analyze(args.perf, args.stderr, args.benchmark_evidence,
                             runtime=args.benchmark_runtime, route=args.benchmark_route,
                             launcher=args.benchmark_launcher, flip_baseline=args.flip_baseline)
    except (PerfAttributionError, PerfSummaryError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    if args.format == "json":
        print(json.dumps(result, indent=2, sort_keys=True))
    elif "delta" in result:
        print(render_diff_markdown(result))
    else:
        print(render_markdown(result))
    for warning in _all_warnings(result):
        print(f"warning: {warning}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
