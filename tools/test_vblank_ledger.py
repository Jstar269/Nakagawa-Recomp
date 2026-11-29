#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Contract tests for the whole-run VBLANK ledger audit.

Every fixture here is synthetic: a run's own ``perf.csv`` shape and the runtime's
own ledger lines, with no title and no private input.  The point of the tool is
that a catch-up burst cannot read as over-delivery, so the corpus contains exactly
that: runs whose best seconds look fast, whose whole-run ratio is anchored, and
whose ledger identity is broken.
"""

from __future__ import annotations

import csv
import io
import tempfile
import unittest
from pathlib import Path
from typing import TextIO, cast

try:
    import vblank_ledger
except ModuleNotFoundError:
    from tools import vblank_ledger

SOURCE_HZ = 60000.0 / 1001.0

PERF_HEADER = "vblank_total,wall_ms,fps,frame_ms,vblank_hz,cpu_ms,ge_wait_ms,present_ms,idle_ms\n"


def perf_rows(episodes: list[int], wall_ms: float = 1000.5, fps: float = 28.0,
              lead_rows: int = 0) -> str:
    """A perf.csv whose presenting seconds deliver ``episodes`` each."""
    out = io.StringIO()
    out.write(PERF_HEADER)
    total = 0
    if lead_rows:
        # The pre-presentation index scan: one enormous interval that presented
        # nothing and must not enter either side of the ratio.
        out.write(f"0,{lead_rows * 1000.0},0.000,0.000,0.000,0,0,0,0\n")
    for count in episodes:
        hz = count / (wall_ms / 1000.0)
        out.write(
            f"{total + count},{wall_ms},{fps:.3f},35.750,{hz:.3f},47.0,0.2,7.2,945.0\n"
        )
        total = total + count
    return out.getvalue()


def stderr_log(owed: int, coalesced: int, delivered: int, dropped: int, in_flight: int,
               masked: int, late_owed: int = 0, late_delivered: int = 0,
               reports: int = 1) -> str:
    lines = []
    for index in range(reports):
        share = (index + 1) / reports
        o = round(owed * share)
        c = round(coalesced * share)
        d = round(delivered * share)
        drop = round(dropped * share)
        flying = o + c - d - drop
        lo = round(late_owed * share)
        ld = round(late_delivered * share)
        lines.append(
            f"PERF_ATTRIB vblank_late total={lo} lost_ms=0 masked_periods={round(masked * share)} "
            f"collapsed_periods=0"
        )
        lines.append(
            f"PERF_ATTRIB vblank_owed owed={o} coalesced={c} delivered={d} dropped={drop} "
            f"in_flight={flying} late_owed={lo} late_delivered={ld}"
        )
    return "\n".join(lines) + "\n"


class VblankLedgerTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.addCleanup(self.tmp.cleanup)

    def write(self, name: str, text: str) -> Path:
        path = self.dir / name
        path.write_text(text, encoding="utf-8")
        return path

    def run_tool(self, perf: str, log: str, *extra: str) -> tuple[int, str]:
        perf_path = self.write("perf.csv", perf)
        log_path = self.write("stderr_run.log", log)
        out = io.StringIO()
        import contextlib

        with contextlib.redirect_stdout(out):
            code = vblank_ledger.main(
                ["--perf", str(perf_path), "--stderr", str(log_path), *extra]
            )
        return code, out.getvalue()

    def test_anchored_run_passes_on_the_whole_run(self) -> None:
        # 300 anchored seconds: 60 episodes per 1.0005 s interval is 59.97 Hz
        # against a 59.94 Hz source.
        perf = perf_rows([60] * 300)
        log = stderr_log(owed=17983, coalesced=1, delivered=17984, dropped=0,
                         in_flight=0, masked=1, late_owed=100, late_delivered=100)
        code, out = self.run_tool(perf, log)
        self.assertEqual(code, 0, out)
        self.assertIn("verdict=PASS", out)
        self.assertIn("VBLANK_CHECK: rate PASS", out)
        self.assertIn("VBLANK_CHECK: identity PASS", out)

    def test_a_catch_up_burst_cannot_read_as_over_delivery(self) -> None:
        # 58 ordinary seconds, then two seconds that deliver the episodes a long
        # guest stretch held, and four that lag: the burst seconds read 62 Hz and
        # the whole run is still anchored.  This is the case a per-second mean (or a
        # sorted "worst 30 seconds" window) reports as over-delivery.
        episodes = [60] * 58 + [62, 62] + [57] * 4
        perf = perf_rows(episodes)
        log = stderr_log(owed=sum(episodes), coalesced=0, delivered=sum(episodes),
                         dropped=0, in_flight=0, masked=0)
        code, out = self.run_tool(perf, log)
        self.assertEqual(code, 0, out)
        self.assertIn("VBLANK_CHECK: rate PASS", out)
        # The burst is still visible, as a count and not as a rate.
        self.assertIn("62: 2", out)
        self.assertIn("57: 4", out)

    def test_over_delivery_fails_and_names_the_excess(self) -> None:
        # 2.5% fast: 3030 episodes over 300 anchored seconds.
        perf = perf_rows([61] * 300, wall_ms=1000.0)
        log = stderr_log(owed=17983, coalesced=0, delivered=17983 + 1499, dropped=0,
                         in_flight=0, masked=0)
        code, out = self.run_tool(perf, log)
        self.assertEqual(code, 1)
        self.assertIn("VBLANK_CHECK: rate FAIL", out)
        self.assertIn("verdict=FAIL", out)
        # The excess is reported in episodes and in Hz, not as a ratio alone.
        self.assertIn("excess_hz=+", out)

    def test_under_delivery_fails(self) -> None:
        perf = perf_rows([58] * 300, wall_ms=1000.0)
        log = stderr_log(owed=17395, coalesced=0, delivered=17395, dropped=0,
                         in_flight=0, masked=0)
        code, out = self.run_tool(perf, log)
        self.assertEqual(code, 1)
        self.assertIn("VBLANK_CHECK: rate FAIL", out)

    def test_a_broken_ledger_identity_is_a_bookkeeping_failure(self) -> None:
        perf = perf_rows([60] * 300)
        # The runtime's own residual is 0, but the line claims 7 are still owed: a
        # bookkeeping bug, reported as one rather than absorbed into a rate.
        log = (
            "PERF_ATTRIB vblank_late total=0 lost_ms=0 masked_periods=1 collapsed_periods=0\n"
            "PERF_ATTRIB vblank_owed owed=17983 coalesced=1 delivered=17984 dropped=0 "
            "in_flight=7 late_owed=0 late_delivered=0\n"
        )
        code, out = self.run_tool(perf, log)
        self.assertEqual(code, 1)
        self.assertIn("VBLANK_CHECK: identity FAIL", out)
        self.assertIn("residual=0", out)

    def test_a_masked_window_credited_beyond_its_periods_fails(self) -> None:
        perf = perf_rows([60] * 300)
        # 5 coalesced episodes for 1 masked period, with 0 still in flight: a masked
        # window delivered more than the window covered.
        log = stderr_log(owed=17983, coalesced=5, delivered=17988, dropped=0,
                         in_flight=0, masked=1)
        code, out = self.run_tool(perf, log)
        self.assertEqual(code, 1)
        self.assertIn("VBLANK_CHECK: masked FAIL", out)
        self.assertIn("credit=+4", out)

    def test_masked_credit_within_the_in_flight_residual_passes(self) -> None:
        perf = perf_rows([60] * 300)
        log = stderr_log(owed=17983, coalesced=5, delivered=17984, dropped=0,
                         in_flight=4, masked=1)
        code, out = self.run_tool(perf, log)
        self.assertEqual(code, 0, out)
        self.assertIn("VBLANK_CHECK: masked PASS", out)

    def test_absent_ledger_is_skipped_not_passed(self) -> None:
        perf = perf_rows([60] * 300)
        code, out = self.run_tool(perf, "PERF vblank_total=0 wall_ms=1.0\n")
        self.assertIn("VBLANK_CHECK: identity SKIP", out)
        self.assertIn("VBLANK_CHECK: masked SKIP", out)
        # The rate was still judged, and it passed; the skips are named, not silent.
        self.assertIn("VBLANK_CHECK: rate PASS", out)
        self.assertIn("verdict=PASS", out)
        self.assertEqual(code, 0)

    def test_no_perf_csv_is_not_a_verdict(self) -> None:
        out = io.StringIO()
        import contextlib

        with contextlib.redirect_stdout(out):
            code = vblank_ledger.main([])
        self.assertEqual(code, 1)
        self.assertIn("verdict=NOT_RUN", out.getvalue())

    def test_presenting_alone_is_not_a_verdict(self) -> None:
        # Seconds that presented, with no wall time: the rate cannot be judged and,
        # without --stderr, neither can the ledger.  Counting the presenting window
        # would turn a run where nothing was judged into a PASS.
        import contextlib

        for wall in ("", "0"):
            with self.subTest(wall_ms=wall):
                lines = [PERF_HEADER.rstrip("\n")]
                for second in range(1, 4):
                    lines.append(f"{second * 60},{wall},28.000,35.750,59.970,47.0,0.2,7.2,945.0")
                perf_path = self.write("perf.csv", "\n".join(lines) + "\n")
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    code = vblank_ledger.main(["--perf", str(perf_path)])
                text = out.getvalue()
                self.assertIn("VBLANK_CHECK: presenting INFO presenting_s=3", text)
                self.assertIn("VBLANK_CHECK: rate SKIP", text)
                self.assertIn("verdict=NOT_RUN", text)
                self.assertNotIn("verdict=PASS", text)
                self.assertEqual(code, 1, text)

    def test_the_index_scan_is_excluded_from_both_sides(self) -> None:
        # 120 leading seconds of scan, then 300 presenting seconds.  Including the
        # scan's wall time would report a large deficit.
        perf = perf_rows([60] * 300, lead_rows=120)
        log = stderr_log(owed=17983, coalesced=0, delivered=17983, dropped=0,
                         in_flight=0, masked=0)
        code, out = self.run_tool(perf, log)
        self.assertEqual(code, 0, out)
        self.assertIn("presenting_s=300", out)
        self.assertIn("VBLANK_CHECK: rate PASS", out)

    def test_a_mid_run_second_without_a_present_is_excluded_from_both_sides(self) -> None:
        # 150 presenting seconds, 10 loading seconds that present nothing while
        # VBLANK keeps running at 60 episodes each, then 150 more presenting
        # seconds.  Counting the stall's episodes without its wall time would
        # read as about 600 phantom episodes of over-delivery.
        lines = perf_rows([60] * 150).splitlines()
        total = 60 * 150
        for _ in range(10):
            total += 60
            lines.append(f"{total},1000.5,0.000,0.000,59.970,0,0,0,1000.0")
        for _ in range(150):
            total += 60
            lines.append(f"{total},1000.5,28.000,35.750,59.970,47.0,0.2,7.2,945.0")
        log = stderr_log(owed=total, coalesced=0, delivered=total, dropped=0,
                         in_flight=0, masked=0)
        code, out = self.run_tool("\n".join(lines) + "\n", log)
        self.assertEqual(code, 0, out)
        self.assertIn("presenting_s=300", out)
        self.assertIn("delivered=18000", out)
        self.assertIn("VBLANK_CHECK: rate PASS", out)
        cadence = vblank_ledger.measure_cadence(vblank_ledger.read_perf(self.dir / "perf.csv"))
        assert cadence is not None
        self.assertEqual(dict(cadence.per_second_counts), {60: 300})

    def test_an_empty_perf_csv_reports_one_presenting_skip_with_its_reason(self) -> None:
        log = stderr_log(owed=60, coalesced=0, delivered=60, dropped=0, in_flight=0, masked=0)
        code, out = self.run_tool(PERF_HEADER, log)
        presenting = [line for line in out.splitlines() if line.startswith("VBLANK_CHECK: presenting")]
        self.assertEqual(len(presenting), 1, out)
        self.assertIn("has no rows", presenting[0])
        self.assertIn("VBLANK_CHECK: rate SKIP", out)

    def test_a_malformed_column_is_not_silently_zero(self) -> None:
        body = perf_rows([60] * 300)
        body = body.replace("28.000,35.750,59.970", "28.000,35.750,not-a-number", 1)
        path = self.write("perf.csv", body)
        rows = vblank_ledger.read_perf(path)
        self.assertEqual(vblank_ledger._number(rows[0], "vblank_hz"), None)
        cadence = vblank_ledger.measure_cadence(rows)
        assert cadence is not None
        # A second with no readable cadence reading is left out of the per-second
        # mean, not counted as 0 Hz: the 299 readable rows all say 59.970, and the
        # bad row counted as 0 Hz would pull the mean down to about 59.770.
        self.assertAlmostEqual(cadence.per_second_mean_hz, 59.970, places=3)

    def test_source_rate_is_the_rational_one(self) -> None:
        self.assertAlmostEqual(vblank_ledger.SOURCE_HZ, 59.94005994, places=6)
        self.assertEqual(vblank_ledger.SOURCE_HZ, SOURCE_HZ, "the fixtures assume the tool's rate")

    def test_consecutive_intervals_pass_rate_and_identity(self) -> None:
        """Two consecutive 60 Hz one-second intervals pass the rate and identity checks."""
        perf = perf_rows([60, 60])
        log = stderr_log(owed=120, coalesced=0, delivered=120, dropped=0, in_flight=0, masked=0)
        code, out = self.run_tool(perf, log)
        self.assertEqual(code, 0, out)
        self.assertIn("VBLANK_CHECK: rate PASS", out)
        self.assertIn("VBLANK_CHECK: identity PASS", out)

        cadence = vblank_ledger.measure_cadence(vblank_ledger.read_perf(self.dir / "perf.csv"))
        assert cadence is not None
        self.assertEqual(cadence.delivered, 120)

    def test_stderr_log_streams_in_bounded_line_reads(self) -> None:
        from unittest import mock

        limit = 160
        noise = "NOISE " + ("x" * (limit * 3)) + "\n"
        log_text = (
            noise
            + stderr_log(owed=120, coalesced=1, delivered=121, dropped=0,
                         in_flight=0, masked=1, reports=3)
        )
        perf_path = self.write("perf.csv", perf_rows([60, 60]))
        log_path = self.write("stderr_run.log", log_text)

        readline_sizes: list[int] = []
        read_called = False
        real_open = Path.open

        class RecordingHandle:
            def __init__(self, inner: TextIO) -> None:
                self._inner: TextIO = inner

            def read(self, size: int = -1) -> str:
                nonlocal read_called
                read_called = True
                return self._inner.read(size)

            def readline(self, size: int = -1) -> str:
                readline_sizes.append(size)
                return self._inner.readline(size)

            def __enter__(self):
                return self

            def __exit__(self, *exc):
                return self._inner.__exit__(*exc)

        def wrapped_open(path_self: Path, mode: str = "r", *args, **kwargs):
            handle = real_open(path_self, mode, *args, **kwargs)
            if path_self.resolve() == log_path.resolve():
                return RecordingHandle(cast(TextIO, handle))
            return handle

        out = io.StringIO()
        import contextlib

        with mock.patch.object(vblank_ledger, "MAX_LINE_CHARS", limit), \
                mock.patch.object(Path, "open", wrapped_open), \
                contextlib.redirect_stdout(out):
            code = vblank_ledger.main(["--perf", str(perf_path), "--stderr", str(log_path)])

        self.assertEqual(code, 0, out.getvalue())
        self.assertFalse(read_called, "stderr log must stream line by line, never via whole-file read()")
        self.assertTrue(readline_sizes)
        self.assertTrue(all(size == limit + 1 for size in readline_sizes), readline_sizes)
        self.assertIn("VBLANK_CHECK: identity PASS", out.getvalue())
        self.assertIn("VBLANK_CHECK: masked PASS", out.getvalue())
        self.assertIn("VBLANK_AUDIT: verdict=PASS", out.getvalue())

    def test_overlong_truncated_ledger_row_is_refused_not_accepted(self) -> None:
        perf = perf_rows([60, 60])
        huge_digits = "9" * 5000

        # A 5,000-digit vblank_owed row exceeds the bounded line length and must be refused visibly,
        # never parsed on truncated digits as a passing identity check.
        owed_overlong = (
            "PERF_ATTRIB vblank_late total=0 lost_ms=0 masked_periods=0 collapsed_periods=0\n"
            f"PERF_ATTRIB vblank_owed owed=120 coalesced=0 delivered=120 dropped=0 "
            f"in_flight=0 late_owed=0 late_delivered={huge_digits}\n"
        )
        code, out = self.run_tool(perf, owed_overlong)
        self.assertEqual(code, 1, out)
        self.assertIn("VBLANK_CHECK: identity FAIL", out)
        self.assertIn("truncated", out)
        self.assertIn("VBLANK_AUDIT: verdict=FAIL", out)
        self.assertNotIn("VBLANK_CHECK: identity PASS", out)

        # Same for a 5,000-digit vblank_late row affecting the masked check.
        late_overlong = (
            f"PERF_ATTRIB vblank_late total=0 lost_ms=0 masked_periods=0 "
            f"collapsed_periods={huge_digits}\n"
            "PERF_ATTRIB vblank_owed owed=120 coalesced=0 delivered=120 dropped=0 "
            "in_flight=0 late_owed=0 late_delivered=0\n"
        )
        code, out = self.run_tool(perf, late_overlong)
        self.assertEqual(code, 1, out)
        self.assertIn("VBLANK_CHECK: masked FAIL", out)
        self.assertIn("truncated", out)
        self.assertIn("VBLANK_AUDIT: verdict=FAIL", out)
        self.assertNotIn("VBLANK_CHECK: masked PASS", out)


class LedgerReportShapeTest(unittest.TestCase):
    def test_every_check_line_names_a_status_and_a_number(self) -> None:
        report = vblank_ledger.Report()
        report.note("presenting", "presenting_s=3")
        report.add("identity", None, "no ledger")
        report.add("rate", False, "ratio=1.020")
        report.add("masked", True, "credit=+0")
        text = report.render().splitlines()
        self.assertEqual(len(text), 5)
        self.assertTrue(text[0].startswith("VBLANK_CHECK: presenting INFO presenting_s=3"))
        self.assertIn("SKIP", text[1])
        self.assertIn("FAIL", text[2])
        self.assertIn("PASS", text[3])
        self.assertIn("verdict=FAIL checks=2 failures=1", text[4])
        self.assertEqual(report.failures, 1)
        # The informational line is reported but is not a judged check.
        self.assertEqual(report.judged, 2)


class PerfCsvShapeTest(unittest.TestCase):
    def test_reader_uses_the_header_the_runtime_writes(self) -> None:
        text = perf_rows([60, 59, 61])
        rows = list(csv.DictReader(io.StringIO(text)))
        self.assertEqual([int(r["vblank_total"]) for r in rows], [60, 119, 180])
        self.assertIn("vblank_hz", rows[0])


if __name__ == "__main__":
    unittest.main()
