#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Judge one run's VBLANK delivery against the display source that owed it.

A run's own artifacts already answer the only question that matters about pacing --
is the guest being told about MORE VBLANK episodes than the 60000/1001 Hz source
produced, which would run the game fast -- but only if they are read together and
over the WHOLE run:

    logs/perf.csv          one-second intervals; ``vblank_total`` is cumulative
                           episodes actually delivered (src/rt/perf.c counts one per
                           delivered episode) and ``wall_ms`` is that interval's
                           host wall time
    logs/stderr_run.log    ``PERF_ATTRIB vblank_owed`` / ``vblank_late`` ledgers

A per-second ``vblank_hz`` column cannot answer it.  A second holds 59, 60 or 61
episodes, so its ratio is quantised: 60 episodes in a 1.0005 s interval reads
59.94 Hz while 61 in the same interval reads 60.94 Hz.  Selecting the best-looking
seconds, or averaging the ratios, therefore reports a rate the run never delivered.
Over the whole run the quantisation averages out and the ratio is exact.

Checks, each with a number:

    presenting   the window judged: seconds that presented a frame, and its wall
                 time.  The pre-presentation index scan, and any later second
                 that presented nothing, is excluded on both sides.  It is
                 ``INFO``, not a check: it describes the window the rate is judged
                 over and does not count towards a verdict on its own.
    identity     owed + coalesced == delivered + dropped + in_flight, from the
                 runtime's own ledger.  A mismatch is a bookkeeping bug, reported
                 as such rather than absorbed into a rate.
    rate         delivered / source periods, source periods = presenting wall time
                 x 60000/1001.  A ratio above 1 is over-delivery and below 1 is
                 under-delivery; both fail, with the excess or deficit in episodes
                 and in Hz.
    masked       episodes credited to masked windows minus the periods that
                 actually elapsed with interrupts clear.  Positive beyond the
                 in-flight residual is a masked window credited twice.

Nothing here knows what produced the telemetry: the same command judges a showcase,
a title route or a bare idle soak.  A missing artifact is reported as ``SKIP`` with
its reason, never as a pass, and a run where no check could run is ``NOT_RUN``.

    python tools/vblank_ledger.py --perf logs/perf.csv --stderr logs/stderr_run.log
"""

from __future__ import annotations

import argparse
import csv
import re
import sys
from collections import Counter
from collections.abc import Iterator
from dataclasses import dataclass, field
from pathlib import Path

#: The PSP display source, 60000/1001 Hz, as the runtime's rational deadline.
SOURCE_HZ = 60000.0 / 1001.0
#: Maximum characters retained per streamed stderr line (matching tools/perf_attribution.py:MAX_LINE_CHARS).
MAX_LINE_CHARS = 4096

LATE_ROW = re.compile(
    r"^PERF_ATTRIB vblank_late total=(\d+) lost_ms=(\d+) masked_periods=(\d+) "
    r"collapsed_periods=(\d+)",
    re.MULTILINE,
)
OWED_ROW = re.compile(
    r"^PERF_ATTRIB vblank_owed owed=(\d+) coalesced=(\d+) delivered=(\d+) "
    r"dropped=(\d+) in_flight=(\d+) late_owed=(\d+) late_delivered=(\d+)",
    re.MULTILINE,
)


@dataclass
class Report:
    checks: list[tuple[str, bool | None, str]] = field(default_factory=list)
    #: Names recorded with :meth:`note`: reported with their numbers, never judged.
    informational: set[str] = field(default_factory=set)

    def add(self, name: str, ok: bool | None, detail: str) -> None:
        self.checks.append((name, ok, detail))

    def note(self, name: str, detail: str) -> None:
        """Record a line that describes the run but judges nothing, so it is not a check."""
        self.informational.add(name)
        self.checks.append((name, None, detail))

    @property
    def failures(self) -> int:
        return sum(1 for _, ok, _ in self.checks if ok is False)

    @property
    def judged(self) -> int:
        return sum(1 for _, ok, _ in self.checks if ok is not None)

    def line(self, name: str, ok: bool | None, detail: str) -> str:
        if ok is None:
            status = "INFO" if name in self.informational else "SKIP"
        else:
            status = "PASS" if ok else "FAIL"
        return f"VBLANK_CHECK: {name} {status} {detail}"

    def render(self) -> str:
        lines = [self.line(*check) for check in self.checks]
        if not self.judged:
            lines.append("VBLANK_AUDIT: verdict=NOT_RUN checks=0 failures=0")
        else:
            verdict = "FAIL" if self.failures else "PASS"
            lines.append(
                f"VBLANK_AUDIT: verdict={verdict} checks={self.judged} failures={self.failures}"
            )
        return "\n".join(lines)


def _number(row: dict[str, str], key: str) -> float | None:
    raw = row.get(key)
    if raw in (None, ""):
        return None
    try:
        return float(raw)
    except ValueError:
        return None


def presenting_window(rows: list[dict[str, str]]) -> list[tuple[int, dict[str, str]]]:
    """Rows that presented a frame, in file order, with the row index.

    The pre-presentation index scan is one enormous interval with ``fps`` 0; keeping
    it would divide delivered episodes by a wall time in which the source was not
    yet running.
    """
    return [(index, row) for index, row in enumerate(rows) if (_number(row, "fps") or 0.0) > 0.0]


def read_perf(path: Path) -> list[dict[str, str]]:
    with path.open(encoding="utf-8", errors="ignore", newline="") as handle:
        return list(csv.DictReader(handle))


@dataclass
class Cadence:
    presenting_s: int
    wall_s: float
    source_periods: float
    delivered: int
    ratio: float
    per_second_mean_hz: float
    per_second_counts: Counter


def measure_cadence(rows: list[dict[str, str]]) -> Cadence | None:
    window = presenting_window(rows)
    if not window:
        return None
    wall_s = 0.0
    delivered = 0
    # ``vblank_total`` is cumulative, so a presenting second delivered its reading less
    # the row before it.  Summing those per-row differences keeps delivered episodes
    # and wall time over the same rows: a second that presented nothing (the index
    # scan, or a loading stall mid-run while VBLANK keeps running) is left out of both.
    # The per-second counts are what the quantisation argument is about, so they are
    # reported, not smoothed away.
    counts: Counter = Counter()
    for index, row in window:
        wall_s += (_number(row, "wall_ms") or 0.0) / 1000.0
        previous = int(_number(rows[index - 1], "vblank_total") or 0.0) if index > 0 else 0
        count = int(_number(row, "vblank_total") or 0.0) - previous
        delivered += count
        counts[count] += 1
    periods = wall_s * SOURCE_HZ
    per_second = [
        (_number(row, "vblank_hz") or 0.0)
        for _, row in window
        if (_number(row, "vblank_hz") or 0.0) > 0.0
    ]
    return Cadence(
        presenting_s=len(window),
        wall_s=wall_s,
        source_periods=periods,
        delivered=delivered,
        ratio=(delivered / periods) if periods > 0.0 else 0.0,
        per_second_mean_hz=(sum(per_second) / len(per_second)) if per_second else 0.0,
        per_second_counts=counts,
    )


def check_presenting(report: Report, cadence: Cadence | None) -> None:
    if cadence is None:
        report.add("presenting", None, "no perf.csv second presented a frame")
        return
    report.note(
        "presenting",
        f"presenting_s={cadence.presenting_s} wall_s={cadence.wall_s:.3f} "
        f"source_periods={cadence.source_periods:.1f} delivered={cadence.delivered}",
    )


def check_rate(report: Report, cadence: Cadence | None, max_ratio: float, min_ratio: float) -> None:
    if cadence is None or cadence.source_periods <= 0.0:
        report.add("rate", None, "no presenting wall time to compare against")
        return
    ok = min_ratio <= cadence.ratio <= max_ratio
    excess = cadence.delivered - cadence.source_periods
    detail = (
        f"ratio={cadence.ratio:.5f} band=[{min_ratio:.5f},{max_ratio:.5f}] "
        f"excess_episodes={excess:+.0f} excess_hz={excess / cadence.wall_s:+.3f} "
        f"per_second_mean_hz={cadence.per_second_mean_hz:.2f} "
        f"per_second_delivered={dict(sorted(cadence.per_second_counts.items()))}"
    )
    report.add("rate", ok, detail)


def _iter_log_lines(path: Path) -> Iterator[tuple[str, bool]]:
    """Stream physical lines from *path*, reading at most ``MAX_LINE_CHARS + 1`` chars per call.

    Yields ``(head, truncated)`` where ``truncated`` is True when a physical line exceeded
    ``MAX_LINE_CHARS`` characters before its newline or EOF.
    """
    limit = MAX_LINE_CHARS + 1
    with path.open("r", encoding="utf-8", errors="ignore") as handle:
        while True:
            chunk = handle.readline(limit)
            if not chunk:
                return
            if len(chunk) == limit and not chunk.endswith("\n"):
                head = chunk
                while chunk and not chunk.endswith("\n"):
                    chunk = handle.readline(limit)
                yield head.rstrip("\r\n"), True
            else:
                yield chunk.rstrip("\r\n"), False


def _scan_stderr_ledgers(
    path: Path,
) -> tuple[tuple[str, ...] | None, tuple[str, ...] | None, str | None, str | None]:
    """Stream *path* once and retain the final vblank_owed/vblank_late rows or truncation errors."""
    last_owed: tuple[str, ...] | None = None
    last_late: tuple[str, ...] | None = None
    owed_error: str | None = None
    late_error: str | None = None
    for line, truncated in _iter_log_lines(path):
        if truncated:
            if line.startswith("PERF_ATTRIB vblank_owed "):
                owed_error = f"refused truncated PERF_ATTRIB vblank_owed row (> {MAX_LINE_CHARS} chars)"
                last_owed = None
            elif line.startswith("PERF_ATTRIB vblank_late "):
                late_error = f"refused truncated PERF_ATTRIB vblank_late row (> {MAX_LINE_CHARS} chars)"
                last_late = None
            continue
        owed_match = OWED_ROW.match(line)
        if owed_match:
            last_owed = owed_match.groups()
            continue
        late_match = LATE_ROW.match(line)
        if late_match:
            last_late = late_match.groups()
    return last_owed, last_late, owed_error, late_error


def _report_identity(
    report: Report,
    last_owed: tuple[str, ...] | None,
    owed_error: str | None = None,
) -> None:
    if owed_error is not None:
        report.add("identity", False, owed_error)
        return
    if last_owed is None:
        report.add(
            "identity", None, "no PERF_ATTRIB vblank_owed ledger in the stderr log (run with SR_PERF=1)"
        )
        return
    owed_total, coalesced, delivered, dropped, in_flight, late_owed, late_delivered = (
        int(count) for count in last_owed
    )
    residual = owed_total + coalesced - delivered - dropped
    ok = residual == in_flight
    report.add(
        "identity",
        ok,
        f"owed={owed_total} coalesced={coalesced} delivered={delivered} dropped={dropped} "
        f"in_flight={in_flight} residual={residual} late_owed={late_owed} "
        f"late_delivered={late_delivered}",
    )


def _report_masked(
    report: Report,
    last_owed: tuple[str, ...] | None,
    last_late: tuple[str, ...] | None,
    owed_error: str | None = None,
    late_error: str | None = None,
) -> None:
    if late_error is not None:
        report.add("masked", False, late_error)
        return
    if owed_error is not None:
        report.add("masked", False, owed_error)
        return
    if last_owed is None or last_late is None:
        report.add("masked", None, "no vblank ledger in the stderr log (run with SR_PERF=1)")
        return
    _owed, coalesced, _delivered, _dropped, in_flight, _late_owed, _late_delivered = (
        int(count) for count in last_owed
    )
    masked_periods = int(last_late[2])
    credit = coalesced - masked_periods
    ok = credit <= in_flight
    report.add(
        "masked",
        ok,
        f"coalesced={coalesced} masked_periods={masked_periods} credit={credit:+d} "
        f"in_flight={in_flight}",
    )


def check_identity(report: Report, text: str | None) -> None:
    if text is None:
        report.add("identity", None, "no stderr log given (--stderr)")
        return
    owed = OWED_ROW.findall(text)
    # The runtime reports the cumulative ledger periodically; the last line covers the whole run.
    _report_identity(report, owed[-1] if owed else None)


def check_masked(report: Report, text: str | None) -> None:
    if text is None:
        report.add("masked", None, "no stderr log given (--stderr)")
        return
    owed = OWED_ROW.findall(text)
    late = LATE_ROW.findall(text)
    _report_masked(report, owed[-1] if owed else None, late[-1] if late else None)


def audit(args: argparse.Namespace) -> Report:
    report = Report()
    perf: Path | None = args.perf
    rows = read_perf(perf) if perf else []
    cadence = measure_cadence(rows) if rows else None
    if perf and not rows:
        # One presenting row, with the real reason, not a second "no second presented".
        report.add("presenting", None, f"{perf} has no rows")
    else:
        check_presenting(report, cadence)
    check_rate(report, cadence, args.max_ratio, args.min_ratio)
    if args.stderr is None:
        check_identity(report, None)
        check_masked(report, None)
    else:
        last_owed, last_late, owed_error, late_error = _scan_stderr_ledgers(args.stderr)
        _report_identity(report, last_owed, owed_error)
        _report_masked(report, last_owed, last_late, owed_error, late_error)
    return report


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--perf", type=Path, help="logs/perf.csv from the run")
    parser.add_argument("--stderr", type=Path, help="logs/stderr_run.log from the same run")
    parser.add_argument(
        "--max-ratio",
        type=float,
        default=1.005,
        help="largest delivered/source ratio that is still anchored (default 1.005)",
    )
    parser.add_argument(
        "--min-ratio",
        type=float,
        default=0.995,
        help="smallest delivered/source ratio that is still anchored (default 0.995)",
    )
    args = parser.parse_args(argv)
    for name in ("perf", "stderr"):
        path = getattr(args, name)
        if path is not None and not path.is_file():
            print(f"VBLANK_LEDGER: {name} {path} is not a file", file=sys.stderr)
            return 2
    report = audit(args)
    print(report.render())
    return 1 if (report.failures or not report.judged) else 0


if __name__ == "__main__":
    sys.exit(main())
