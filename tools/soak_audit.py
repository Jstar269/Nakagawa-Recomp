# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Judge one soak run from the telemetry the runtime already writes.

A long run is only evidence if something states what "healthy" meant. This tool takes the
three artifacts a run already produces -- ``logs/perf.csv`` (one row per wall second),
``logs/stderr_run.log`` (PERF, route narration, audio totals, fatal markers) and, when the
caller samples it, a process-metrics CSV -- and answers one question per assertion with a
number, so a reader never has to trust a summary sentence.

    presenting   fraction of seconds that presented a frame, and the longest stall
    cadence      vblank Hz over the presenting window (mean, worst second, p5)
    memory       working set / private bytes growth after warm-up
    handles      handle-count growth after warm-up
    audio        underruns / overruns / pushed frames from the runtime's own counters
    audio_drift  queue depth over time: bounded, and not accumulating across the run
    route        ROUTE_OK present when a route program was loaded
    fatal        FATAL / ROUTE_FAIL / watchdog / access-violation markers
    compat_patches  which temporary compatibility patches fired (#1274): reported, not judged,
                 so a defect found in the run can be traced to a patch that was active

Every threshold is a flag; the defaults are the ones the flagship campaign uses. Nothing here
knows what game produced the telemetry, and no assertion is derived from a title: the same
command judges a showcase, a title route or a bare idle soak.

Machine-readable output, one line per assertion, then one summary::

    SOAK_CHECK: cadence PASS mean_hz=59.94 worst_s=58.90 p5_hz=59.10
    SOAK_AUDIT: verdict=PASS checks=7 failures=0 presenting_s=458/460

Exit status is 0 only when at least one assertion was judged and every judged one passed,
1 when one failed, and 77 (verdict=SKIP) when nothing was judged at all. A missing input is
reported as ``SKIP`` with the reason, never as a pass: an absent artifact is not a healthy run,
and a run with nothing measured is not a passing one.
"""

from __future__ import annotations

import argparse
import csv
import json
import re
import sys
from collections.abc import Iterator
from dataclasses import dataclass, field
from pathlib import Path

#: Maximum characters read per bounded stderr readline call (matching tools/perf_attribution.py:MAX_LINE_CHARS).
MAX_LINE_CHARS = 4096
#: Carry-over characters preserved across continuation pieces of an overlong stderr line so
#: unanchored markers (FATAL, ROUTE_OK, AUDIOSTAT_*) straddling a read boundary are still seen
#: (>= 64 chars; 256 also spans full AUDIOSTAT_HOST / AUDIOSTAT_DRIFT tokens in O(1) memory).
#: A row still open at a boundary is carried whole, up to MAX_LINE_CHARS + LINE_CARRY_CHARS
#: characters (_find_piece_matches).
LINE_CARRY_CHARS = 256

FATAL_PATTERNS = (
    "FATAL",
    "ROUTE_FAIL",
    "UNRESOLVED_DISPATCH",
    "watchdog fired",
    "access violation",
    "stack overflow",
    "assertion failed",
)

#: Checks that report and never judge: a PASS from one of these is not evidence the run was
#: healthy, so a run whose only PASS is one of them has nothing judged.
REPORTED_ONLY = frozenset({"compat_patches"})
#: Exit status when no assertion was judged: the automake/meson convention for a skipped test.
EXIT_NOTHING_JUDGED = 77

AUDIOSTAT_HOST = re.compile(
    r"AUDIOSTAT_HOST:\s+state=(\S+)\s+driver=(\S+)\s+pushed=(\d+)\s+underruns=(\d+)\s+"
    r"overruns=(\d+)\s+backpressure=(\d+)"
    # Pause counters sit between backpressure and peak_q; older builds omit them.
    r"(?:\s+pause_enters=\d+\s+pause_held_frames=\d+\s+pause_stash_failures=\d+)?"
    r"\s+peak_q=(\d+)"
    r"(?:\s+queued=(-?\d+)\s+lead_ms=(-?\d+))?"
)
AUDIOSTAT_PUSH = re.compile(
    r"AUDIOSTAT_PUSH:\s+ch=(\d+)\s+calls=(\d+)\s+nonzero_calls=(\d+)\s+frames=(\d+)\s+"
    r"peak=(\d+)\s+clamps=(\d+)\s+dropped=(\d+)\s+snaps=(\d+)"
)
AUDIOSTAT_CB = re.compile(
    r"AUDIOSTAT_CB:\s+calls=(\d+)\s+frames=(\d+)\s+nonzero_frames=(\d+)\s+"
    r"silent_frames=(\d+)\s+peak=(\d+)\s+put_fail=(\d+)\s+play=(\d+)"
)
# The drift telemetry, in every form the runtime prints it: the queue depth the blocking
# output paces against, and the un-consumed audio in milliseconds. The runtime prints the
# per-window pair itself (AUDIOSTAT_LEAD, in whichever build's mixer is linked) and each host
# mixer prints its own; a build may have any subset. A value of -1 means there was no host
# queue to be ahead of, which is absence of a measurement and never a zero.
AUDIOSTAT_DRIFT = re.compile(
    r"AUDIOSTAT_(?:LEAD|WIN|HOST):[^\n]*?queued=(-?\d+)\s+lead_ms=(-?\d+)"
)
AUDIOSTAT_WIN = re.compile(
    r"AUDIOSTAT_WIN:\s+vbl=(\d+)\s+frames=(\d+)\s+nonzero=(\d+)\s+duty=(\d+)%\s+pushed_total=(\d+)"
    r"(?:\s+queued=(-?\d+)\s+lead_ms=(-?\d+))?"
)
ROUTE_OK = re.compile(r"ROUTE_OK: (\d+) steps completed by vblank (\d+)")
# The runtime's fired-patch report (#1274): one line per patch that fired, then a summary that
# says "fired=0 none" outright. First-hit lines are printed as each patch first fires, so a run
# that died before its report still names what was active.
COMPAT_PATCH_REPORT = re.compile(r"^COMPAT_PATCH_REPORT: fired=(\d+)", re.MULTILINE)
COMPAT_PATCH_FIRED = re.compile(r"^COMPAT_PATCH_FIRED: order=\d+ hits=(\d+) id=(.+)$", re.MULTILINE)
COMPAT_PATCH_FIRST_HIT = re.compile(r"^COMPAT_PATCH_FIRST_HIT: order=\d+ id=(.+)$", re.MULTILINE)


@dataclass
class Check:
    name: str
    status: str          # PASS | FAIL | SKIP
    detail: str = ""

    def line(self) -> str:
        return f"SOAK_CHECK: {self.name} {self.status}" + (f" {self.detail}" if self.detail else "")


@dataclass
class Report:
    checks: list[Check] = field(default_factory=list)

    def add(self, name: str, ok: bool | None, detail: str = "") -> None:
        if ok is None:
            self.add_check(Check(name, "SKIP", detail or "not measured"))
        else:
            self.add_check(Check(name, "PASS" if ok else "FAIL", detail))

    def add_check(self, check: Check) -> None:
        self.checks.append(check)

    @property
    def failures(self) -> int:
        return sum(1 for c in self.checks if c.status == "FAIL")

    @property
    def judged_passes(self) -> int:
        """Passing checks that judged something; compat_patches only reports."""
        return sum(1 for c in self.checks if c.status == "PASS" and c.name not in REPORTED_ONLY)

    def verdict(self) -> str:
        if self.failures:
            return "FAIL"
        return "PASS" if self.judged_passes else "SKIP"

    def exit_status(self) -> int:
        return {"PASS": 0, "FAIL": 1, "SKIP": EXIT_NOTHING_JUDGED}[self.verdict()]

    def render(self) -> str:
        lines = [c.line() for c in self.checks]
        lines.append(
            f"SOAK_AUDIT: verdict={self.verdict()} checks={len(self.checks)} "
            f"failures={self.failures}"
        )
        return "\n".join(lines)

    def as_json(self) -> str:
        return json.dumps(
            {
                "verdict": self.verdict(),
                "checks": [
                    {"name": c.name, "status": c.status, "detail": c.detail} for c in self.checks
                ],
            },
            sort_keys=True,
        )


def _number(row: dict[str, str], key: str, default: float | None = None) -> float | None:
    raw = row.get(key)
    if raw is None or raw == "":
        return default
    try:
        return float(raw)
    except ValueError:
        return default


def read_perf(path: Path) -> list[dict[str, str]]:
    with path.open(newline="", encoding="utf-8", errors="replace") as fh:
        return [row for row in csv.DictReader(fh) if row]


def presenting_window(rows: list[dict[str, str]]) -> tuple[int, list[dict[str, str]]]:
    """Index of the first presenting second and the rows from there on.

    The runtime's own index scan runs before the guest owns a frame, so those seconds carry
    fps 0 by design; counting them as a stall would make every run fail. The first second
    that presented a frame is the boundary, exactly as the flagship baseline check does.
    """
    first = -1
    for i, row in enumerate(rows):
        fps = _number(row, "fps", 0.0) or 0.0
        if fps > 0:
            first = i
            break
    if first < 0:
        return -1, []
    return first, rows[first:]


def check_presenting(report: Report, rows: list[dict[str, str]], min_ratio: float,
                     max_stall_s: float) -> None:
    first, window = presenting_window(rows)
    if first < 0:
        report.add("presenting", False, f"no second presented a frame in {len(rows)} seconds")
        return
    presenting = sum(1 for r in window if (_number(r, "fps", 0.0) or 0.0) > 0)
    ratio = presenting / max(1, len(window))
    longest, run = 0, 0
    for r in window:
        if (_number(r, "fps", 0.0) or 0.0) > 0:
            run = 0
        else:
            run += 1
            longest = max(longest, run)
    ok = ratio >= min_ratio and longest <= max_stall_s
    report.add(
        "presenting",
        ok,
        f"presenting_s={presenting}/{len(window)} ratio={ratio:.3f} min={min_ratio:.2f} "
        f"longest_stall_s={longest} max_stall_s={max_stall_s:.0f} first_row={first}",
    )


def check_cadence(report: Report, rows: list[dict[str, str]], min_hz: float,
                  tail_s: int) -> None:
    _, window = presenting_window(rows)
    # Chronological samples. The tail is the LAST tail_s seconds in time order;
    # sorting happens only to find its worst second and 5th percentile. (Sorting
    # first and then slicing selected the BEST seconds -- a run's backlog catch-up
    # bursts -- and read a 59.94 Hz run as ~61.4 Hz. tools/vblank_ledger.py judges
    # the delivered rate over the whole run.)
    hz = [(_number(r, "vblank_hz", 0.0) or 0.0) for r in window
          if (_number(r, "vblank_hz", 0.0) or 0.0) > 0]
    if len(hz) < max(1, tail_s):
        report.add("cadence", None, f"only {len(hz)} presenting seconds with a cadence sample")
        return
    tail = hz[-tail_s:] if tail_s else hz
    ordered = sorted(tail)
    mean = sum(tail) / len(tail)
    worst = ordered[0]
    p5 = ordered[max(0, int(len(ordered) * 0.05))]
    run_mean = sum(hz) / len(hz)
    ok = p5 >= min_hz
    report.add(
        "cadence",
        ok,
        f"mean_hz={mean:.2f} worst_s={worst:.2f} p5_hz={p5:.2f} run_mean_hz={run_mean:.2f} "
        f"min={min_hz:.2f} window_s={len(tail)}",
    )


def check_growth(report: Report, rows: list[dict[str, str]], key: str, name: str,
                 max_growth_pct: float, warmup_s: int) -> None:
    samples = [(i, _number(r, key)) for i, r in enumerate(rows)]
    series = [(i, v) for i, v in samples if v is not None and v > 0]
    if len(series) < 2:
        report.add(name, None, f"no {key} samples")
        return
    if len(series) <= warmup_s:
        report.add(name, None, f"only {len(series)} {key} samples, warm-up is {warmup_s}")
        return
    start = series[warmup_s][1]
    end = series[-1][1]
    peak = max(v for _, v in series[warmup_s:])
    growth = (end - start) / start * 100.0
    peak_growth = (peak - start) / start * 100.0
    ok = growth <= max_growth_pct and peak_growth <= max_growth_pct
    report.add(
        name,
        ok,
        f"{key}_start={start:.0f} {key}_end={end:.0f} growth_pct={growth:.2f} "
        f"peak_pct={peak_growth:.2f} max={max_growth_pct:.1f} warmup_s={warmup_s}",
    )


ROUTE_NARRATION = re.compile(r"^ROUTE", re.MULTILINE)


def check_route(report: Report, text: str) -> None:
    ok_line = ROUTE_OK.search(text)
    if ok_line:
        report.add("route", True,
                   f"steps={ok_line.group(1)} by_vblank={ok_line.group(2)}")
        return
    if ROUTE_NARRATION.search(text):
        report.add("route", False, "a route program ran but never reported ROUTE_OK")
        return
    report.add("route", None, "no route program in this run")


def lead_series(text: str, readings: list[tuple[str, str]] | None = None) -> list[int]:
    """The un-consumed audio, in milliseconds, in the order the run reported it.

    Every emitter contributes to one series, whichever mixer a build links, and the readings
    keep the order they appear in the log. -1 readings are dropped: they mean the backend had
    no host queue to be ahead of, and a window of pure absence is not a drift of zero.
    """
    if readings is None:
        readings = AUDIOSTAT_DRIFT.findall(text)
    return [int(ms) for _q, ms in readings if int(ms) >= 0]


def _finish_audio(
    report: Report,
    host: list[tuple[str, ...]],
    pushes: list[tuple[str, ...]],
    callbacks: list[tuple[str, ...]],
    windows: list[tuple[str, ...]],
    drift_readings: list[tuple[str, str]],
    max_underruns: int,
    max_drift_ms: int,
    max_drift_net_ms: int,
) -> None:
    if not (host or pushes or callbacks or windows):
        report.add("audio", None, "no audio counters in this run (run with SR_AUDIOSTAT=1)")
        return
    # Indices are capture-group positions in the AUDIOSTAT_* patterns above.
    dropped = sum(int(push[6]) for push in pushes)
    clamps = sum(int(push[5]) for push in pushes)
    put_fail = sum(int(callback[5]) for callback in callbacks)
    under = max((int(host_line[3]) for host_line in host), default=0)
    over = max((int(host_line[4]) for host_line in host), default=0)
    duty = [int(window[3]) for window in windows]
    silent = sum(1 for percent in duty[1:] if percent == 0)
    ok = under <= max_underruns and over <= max_underruns and dropped == 0 and put_fail == 0
    parts = [
        f"underruns={under if host else 'n/a'}",
        f"overruns={over if host else 'n/a'}",
        f"dropped_frames={dropped}",
        f"clamps={clamps}",
        f"cb_put_fail={put_fail}",
        f"max_underruns={max_underruns}",
    ]
    if duty:
        parts.append(f"windows={len(duty)} duty_mean={sum(duty) / len(duty):.1f}%")
        parts.append(f"silent_windows_after_first={silent}")
    if host:
        state, driver, pushed, _, _, back, peak = host[-1][:7]
        parts.insert(0, f"state={state} driver={driver} pushed={pushed} peak_q={peak}")
    else:
        parts.insert(0, "underrun_counters=n/a (not in this backend's telemetry)")
    report.add("audio", ok, " ".join(parts))

    _finish_audio_drift(report, drift_readings, max_drift_ms, max_drift_net_ms)


def check_audio(report: Report, text: str, max_underruns: int, max_drift_ms: int,
                max_drift_net_ms: int) -> None:
    """Judge the audio chain from the run's own counters.

    Two backends print here and they do not print the same thing, so the audit reads both
    rather than assuming one: the host audio backend emits a per-window duty line and
    end-of-run push/callback totals, while the no-host-audio backend emits a single host
    line carrying the underrun counters. Both publish the same drift pair behind
    SR_AUDIOSTAT: the queue depth the blocking output paces against, and the total
    un-consumed audio in milliseconds.
    """
    _finish_audio(
        report,
        AUDIOSTAT_HOST.findall(text),
        AUDIOSTAT_PUSH.findall(text),
        AUDIOSTAT_CB.findall(text),
        AUDIOSTAT_WIN.findall(text),
        AUDIOSTAT_DRIFT.findall(text),
        max_underruns,
        max_drift_ms,
        max_drift_net_ms,
    )


def _finish_audio_drift(
    report: Report,
    readings: list[tuple[str, str]],
    max_drift_ms: int,
    max_drift_net_ms: int,
) -> None:
    series = lead_series("", readings)
    queued = [int(q) for q, _ms in readings if int(q) >= 0]
    if not series:
        report.add("audio_drift", None,
                   "no queue depth in this run's telemetry (run with SR_AUDIOSTAT=1 on a "
                   "backend that has host audio)")
        return
    peak = max(series)
    net = series[-1] - series[0]
    rising = all(b >= a for a, b in zip(series, series[1:], strict=False))
    reasons = []
    if peak > max_drift_ms:
        reasons.append(f"peak_lead={peak}ms > {max_drift_ms}ms")
    if net > max_drift_net_ms:
        reasons.append(f"net_growth={net}ms > {max_drift_net_ms}ms")
    if rising and net > 0:
        reasons.append(f"lead rose at every one of {len(series)} windows")
    detail = (f"samples={len(series)} lead_start_ms={series[0]} lead_end_ms={series[-1]} "
              f"lead_peak_ms={peak} lead_net_ms={net} lead_median_ms={sorted(series)[len(series) // 2]} "
              f"queue_peak_frames={max(queued) if queued else 'n/a'} "
              f"max_drift_ms={max_drift_ms} max_drift_net_ms={max_drift_net_ms}")
    if reasons:
        report.add("audio_drift", False, detail + " failed=" + "; ".join(reasons))
    else:
        report.add("audio_drift", True, detail)


def check_audio_drift(report: Report, text: str, max_drift_ms: int,
                      max_drift_net_ms: int) -> None:
    """Assert the audio chain is not drifting, from the run's own queue readings.

    Two failures matter and neither is visible in a push count. A queue that reaches the
    ring's capacity ends in a clamp, where real guest audio is dropped; a queue that only
    ever grows is drift, which a consumer hears as lag building over minutes even while
    nothing is dropped. So the check is bounded (never above ``--max-drift-ms``) and
    non-accumulating (the end of the run is not meaningfully ahead of where it started), and
    a series that rises at every single window is called out by name.
    """
    _finish_audio_drift(report, AUDIOSTAT_DRIFT.findall(text), max_drift_ms, max_drift_net_ms)


def check_fatal(report: Report, text: str, counts_only: bool = False) -> None:
    """Fail on any fatal marker. A raw marker line can name a host path (a table the
    runtime could not open, for one), so a summary meant for publication (counts_only)
    names only which marker patterns matched, never the line."""
    marked = [line for line in text.splitlines() if any(p in line for p in FATAL_PATTERNS)]
    hits = sorted({line[:120] for line in marked})
    if hits and counts_only:
        kinds = ",".join(p for p in FATAL_PATTERNS if any(p in line for line in marked))
        report.add("fatal", False, f"markers={len(hits)} kinds={kinds}")
    elif hits:
        report.add("fatal", False, f"markers={len(hits)} first={hits[0]!r}")
    else:
        report.add("fatal", True, "no fatal marker")


def check_compat_patches(report: Report, text: str, counts_only: bool) -> None:
    """Name the temporary compatibility patches that fired; never a failure on its own.

    The ids carry title addresses, so a summary meant for publication passes counts_only.
    """
    summary = COMPAT_PATCH_REPORT.search(text)
    if summary:
        fired = [(hits, pid.strip()) for hits, pid in COMPAT_PATCH_FIRED.findall(text)]
        detail = f"fired={summary.group(1)}"
        if summary.group(1) == "0":
            detail += " none"
        elif not counts_only:
            detail += ": " + "; ".join(f"{pid} hits={hits}" for hits, pid in fired)
        report.add("compat_patches", True, detail)
        return
    first_hits = [pid.strip() for pid in COMPAT_PATCH_FIRST_HIT.findall(text)]
    if first_hits:
        detail = f"fired>={len(first_hits)} (no end-of-run report)"
        if not counts_only:
            detail += ": " + "; ".join(first_hits)
        report.add("compat_patches", True, detail)
        return
    report.add("compat_patches", None, "no COMPAT_PATCH_REPORT in the log (build predates #1274?)")


@dataclass
class _LineState:
    """What the matchers of one physical line hand from one piece of it to the next.

    ``resume`` maps each pattern to where, in the line, its last judged match ended; ``hold`` is
    the offset in the current piece of the earliest text a later piece must still see, set by the
    matchers; ``offset`` is where the current piece starts in its line.
    """

    resume: dict[re.Pattern[str], int] = field(default_factory=dict)
    hold: int | None = None
    offset: int = 0


def _iter_log_pieces(
    path: Path, state: _LineState | None = None
) -> Iterator[tuple[str, str, bool, bool, int, int]]:
    """Stream physical lines from *path* as bounded pieces with carry-over.

    Yields ``(piece, line_head, is_first, is_final, offset, carry_limit)`` while requesting at
    most ``MAX_LINE_CHARS + 1`` characters per ``readline`` call. A later piece of a line starts
    with the end of the piece before it: the last ``carry_limit`` characters, or from
    ``state.hold`` when a matcher set it earlier, but never more than ``MAX_LINE_CHARS +
    carry_limit`` characters, so a piece is at most ``2 * MAX_LINE_CHARS + carry_limit + 1``
    characters long.
    """
    if state is None:
        state = _LineState()
    limit = MAX_LINE_CHARS + 1
    carry_limit = min(LINE_CARRY_CHARS, MAX_LINE_CHARS)

    def start_line() -> None:
        state.resume.clear()
        state.hold = None
        state.offset = 0

    def carried(piece: str) -> str:
        keep = len(piece) - carry_limit
        if state.hold is not None:
            keep = min(keep, state.hold)
        keep = max(keep, len(piece) - MAX_LINE_CHARS - carry_limit)
        state.hold = None
        state.offset += keep
        return piece[keep:]

    with path.open("r", encoding="utf-8", errors="replace") as handle:
        while True:
            chunk = handle.readline(limit)
            if not chunk:
                return
            start_line()
            if chunk.endswith("\n") or len(chunk) < limit:
                text = chunk.rstrip("\r\n")
                yield text, text[:120], True, True, 0, carry_limit
                continue
            line_head = chunk[:120]
            nxt = handle.readline(limit)
            if not nxt:
                text = chunk.rstrip("\r\n")
                yield text, text[:120], True, True, 0, carry_limit
                return
            yield chunk, line_head, True, False, 0, carry_limit
            tail = carried(chunk)
            while True:
                if nxt.endswith("\n") or len(nxt) < limit:
                    body = nxt.rstrip("\r\n")
                    yield tail + body, line_head, False, True, state.offset, carry_limit
                    break
                after = handle.readline(limit)
                if not after:
                    body = nxt.rstrip("\r\n")
                    yield tail + body, line_head, False, True, state.offset, carry_limit
                    return
                piece = tail + nxt
                yield piece, line_head, False, False, state.offset, carry_limit
                tail = carried(piece)
                nxt = after


def _find_piece_matches(
    pattern: re.Pattern[str],
    piece: str,
    is_final: bool,
    carry_limit: int,
    state: _LineState,
) -> list[re.Match[str]]:
    """Return the matches of *pattern* in *piece* that are judged here, each once per line.

    A read of the whole line is the reference. In a piece that is not the line's last, a match
    that ends inside the last ``carry_limit`` characters is not judged yet: the boundary may have
    cut its last number or its optional ``queued=... lead_ms=...`` tail. Neither is the text from
    the first place this pattern could still start a match (its literal marker) onwards, since the
    rest of that match may come in a later piece: the lazy ``AUDIOSTAT_DRIFT`` runs from a row with
    no tail to the next tail, however far along the line it is. Both set ``state.hold``, so the
    next piece starts at that text, and ``state.resume`` makes the next piece search from where
    the last judged match ended, as the whole-line read does. Each reading is therefore counted
    once, with its complete numbers, for every row up to ``MAX_LINE_CHARS`` characters long whose
    optional tail is shorter than ``carry_limit``. The carried text never grows past
    ``MAX_LINE_CHARS + carry_limit`` characters: a longer match that a boundary cuts is not
    counted, never counted with a cut number.
    """
    pos = max(0, state.resume.get(pattern, 0) - state.offset)
    if is_final:
        return list(pattern.finditer(piece, pos))
    judged: list[re.Match[str]] = []
    settled_to = len(piece) - carry_limit
    for match in pattern.finditer(piece, pos):
        if match.end() > settled_to:
            break
        judged.append(match)
        pos = match.end()
    state.resume[pattern] = state.offset + pos
    marker = re.match(r"[\w: ]*", pattern.pattern)
    hold = piece.find(marker.group() if marker else "", pos)
    if hold >= 0 and (state.hold is None or hold < state.hold):
        state.hold = hold
    return judged


def _scan_stderr_log(report: Report, path: Path, args: argparse.Namespace) -> None:
    """Stream a run's stderr log once instead of loading the whole file into memory."""
    fatal_hits: set[str] = set()
    fatal_kinds: set[str] = set()
    route_ok: re.Match[str] | None = None
    route_narration = False
    compat_summary: re.Match[str] | None = None
    compat_fired: list[tuple[str, str]] = []
    compat_first_hits: list[str] = []
    host: list[tuple[str, ...]] = []
    pushes: list[tuple[str, ...]] = []
    callbacks: list[tuple[str, ...]] = []
    windows: list[tuple[str, ...]] = []
    drift_readings: list[tuple[str, str]] = []

    state = _LineState()
    for piece, line_head, is_first, is_final, _offset, carry_limit in _iter_log_pieces(path, state):
        matched_fatal = [p for p in FATAL_PATTERNS if p in piece]
        if matched_fatal:
            fatal_hits.add(line_head)
            fatal_kinds.update(matched_fatal)
        if route_ok is None:
            route_matches = _find_piece_matches(ROUTE_OK, piece, is_final, carry_limit, state)
            if route_matches:
                route_ok = route_matches[0]
        if is_first:
            if not route_narration and piece.startswith("ROUTE"):
                route_narration = True
            if compat_summary is None:
                compat_summary = COMPAT_PATCH_REPORT.match(piece)
            fired_match = COMPAT_PATCH_FIRED.match(piece)
            if fired_match:
                compat_fired.append((fired_match.group(1), fired_match.group(2).strip()))
            first_hit_match = COMPAT_PATCH_FIRST_HIT.match(piece)
            if first_hit_match:
                compat_first_hits.append(first_hit_match.group(1).strip())
        if args.audio:
            host.extend(
                match.groups("")
                for match in _find_piece_matches(
                    AUDIOSTAT_HOST, piece, is_final, carry_limit, state
                )
            )
            pushes.extend(
                match.groups("")
                for match in _find_piece_matches(
                    AUDIOSTAT_PUSH, piece, is_final, carry_limit, state
                )
            )
            callbacks.extend(
                match.groups("")
                for match in _find_piece_matches(
                    AUDIOSTAT_CB, piece, is_final, carry_limit, state
                )
            )
            windows.extend(
                match.groups("")
                for match in _find_piece_matches(
                    AUDIOSTAT_WIN, piece, is_final, carry_limit, state
                )
            )
            drift_readings.extend(
                (match.group(1), match.group(2))
                for match in _find_piece_matches(
                    AUDIOSTAT_DRIFT, piece, is_final, carry_limit, state
                )
            )

    hits = sorted(fatal_hits)
    if hits and args.compat_counts_only:
        kinds = ",".join(p for p in FATAL_PATTERNS if p in fatal_kinds)
        report.add("fatal", False, f"markers={len(hits)} kinds={kinds}")
    elif hits:
        report.add("fatal", False, f"markers={len(hits)} first={hits[0]!r}")
    else:
        report.add("fatal", True, "no fatal marker")

    if route_ok:
        report.add("route", True, f"steps={route_ok.group(1)} by_vblank={route_ok.group(2)}")
    elif route_narration:
        report.add("route", False, "a route program ran but never reported ROUTE_OK")
    else:
        report.add("route", None, "no route program in this run")

    if compat_summary:
        detail = f"fired={compat_summary.group(1)}"
        if compat_summary.group(1) == "0":
            detail += " none"
        elif not args.compat_counts_only:
            detail += ": " + "; ".join(f"{pid} hits={h}" for h, pid in compat_fired)
        report.add("compat_patches", True, detail)
    elif compat_first_hits:
        detail = f"fired>={len(compat_first_hits)} (no end-of-run report)"
        if not args.compat_counts_only:
            detail += ": " + "; ".join(compat_first_hits)
        report.add("compat_patches", True, detail)
    else:
        report.add("compat_patches", None, "no COMPAT_PATCH_REPORT in the log (build predates #1274?)")

    if args.audio:
        _finish_audio(
            report, host, pushes, callbacks, windows, drift_readings,
            args.max_underruns, args.max_drift_ms, args.max_drift_net_ms,
        )
    else:
        for name in ("audio", "audio_drift"):
            report.add(name, None,
                       "not judged (pass --audio to read the run's own counters)")


def audit(args: argparse.Namespace) -> Report:
    report = Report()
    if args.perf:
        rows = read_perf(Path(args.perf))
        check_presenting(report, rows, args.min_presenting, args.max_stall_s)
        check_cadence(report, rows, args.min_hz, args.cadence_tail_s)
    else:
        for name in ("presenting", "cadence"):
            report.add(name, None, "no perf.csv given")
    if args.proc:
        proc_rows = read_perf(Path(args.proc))
        check_growth(report, proc_rows, "working_set_kb", "memory_working_set",
                     args.max_growth_pct, args.warmup_s)
        check_growth(report, proc_rows, "private_bytes_kb", "memory_private",
                     args.max_growth_pct, args.warmup_s)
        check_growth(report, proc_rows, "handles", "handles", args.max_growth_pct, args.warmup_s)
    else:
        for name in ("memory_working_set", "memory_private", "handles"):
            report.add(name, None, "no process-metrics CSV given (--proc)")
    if args.stderr:
        _scan_stderr_log(report, Path(args.stderr), args)
    else:
        for name in ("fatal", "route", "compat_patches", "audio", "audio_drift"):
            report.add(name, None, "no stderr log given")
    return report


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--perf", help="logs/perf.csv from the run")
    ap.add_argument("--proc", help="process-metrics CSV: t_s,working_set_kb,private_bytes_kb,handles")
    ap.add_argument("--stderr", help="logs/stderr_run.log from the run")
    ap.add_argument("--min-presenting", type=float, default=0.95)
    ap.add_argument("--max-stall-s", type=float, default=20.0)
    ap.add_argument("--min-hz", type=float, default=59.5)
    ap.add_argument("--cadence-tail-s", type=int, default=30,
                    help="cadence is judged over the last N presenting seconds")
    ap.add_argument("--max-growth-pct", type=float, default=20.0)
    ap.add_argument("--warmup-s", type=int, default=3,
                    help="process samples ignored before the growth baseline")
    ap.add_argument("--max-underruns", type=int, default=0)
    ap.add_argument("--max-drift-ms", type=int, default=500,
                    help="largest un-consumed audio the run's own queue reading may reach")
    ap.add_argument("--max-drift-net-ms", type=int, default=250,
                    help="how far the queue may end up ahead of where it started")
    ap.add_argument("--audio", action="store_true", help="judge the audio counters")
    ap.add_argument("--compat-counts-only", action="store_true",
                    help="report how many compatibility patches fired, not which, and fatal "
                         "marker kinds, not lines (for a public summary)")
    ap.add_argument("--json", action="store_true", help="also print the report as JSON")
    args = ap.parse_args(argv)

    report = audit(args)
    print(report.render())
    if args.json:
        print(report.as_json())
    return report.exit_status()


if __name__ == "__main__":
    sys.exit(main())
