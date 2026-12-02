# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Contract tests for tools/soak_audit.py.

Every fixture is synthetic: the CSVs and log lines are written by this file, so nothing here
depends on a title, a private input or a captured run. What is pinned is the judging logic
and that a *missing* artifact is reported as SKIP with a reason and never
as a pass -- an audit that cannot fail is worse than no audit.
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import TextIO, cast
try:
    import hle_sources
except ModuleNotFoundError:  # Running as ``python -m unittest tools.test_soak_audit``.
    from tools import hle_sources

ROOT = Path(__file__).resolve().parents[1]
PERF_HEADER = "vblank_total,wall_ms,fps,frame_ms,vblank_hz\n"
PROC_HEADER = "t_s,working_set_kb,private_bytes_kb,handles\n"


def _perf(seconds: list[tuple[float, float]]) -> str:
    rows = [PERF_HEADER]
    for vblank_total, (fps, hz) in enumerate(seconds):
        rows.append(f"{vblank_total},{1000.0},{fps},{33.0},{hz}\n")
    return "".join(rows)


def _proc(samples: list[tuple[int, int, int, int]]) -> str:
    rows = [PROC_HEADER]
    for t, ws, priv, handles in samples:
        rows.append(f"{t},{ws},{priv},{handles}\n")
    return "".join(rows)


class SoakAuditTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _write(self, name: str, body: str) -> str:
        path = self.dir / name
        path.write_text(body, encoding="utf-8")
        return str(path)

    def _run(self, *args: str) -> tuple[int, str]:
        proc = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "soak_audit.py"), *args],
            capture_output=True, text=True, timeout=120,
        )
        return proc.returncode, proc.stdout + proc.stderr

    # -- presenting ---------------------------------------------------------
    def test_healthy_run_passes_every_enabled_assertion(self) -> None:
        perf = self._write("perf.csv", _perf([(0.0, 0.0)] * 3 + [(28.0, 59.94)] * 40))
        proc = self._write("proc.csv", _proc([(i * 60, 400_000 + i * 100, 500_000 + i * 100, 900)
                                             for i in range(8)]))
        stderr = self._write("stderr.log", "PERF x\nROUTE_OK: 5 steps completed by vblank 5489\n")
        code, out = self._run("--perf", perf, "--proc", proc, "--stderr", stderr)
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: presenting PASS", out)
        self.assertIn("SOAK_CHECK: cadence PASS", out)
        self.assertIn("SOAK_CHECK: memory_working_set PASS", out)
        self.assertIn("SOAK_CHECK: handles PASS", out)
        self.assertIn("SOAK_CHECK: route PASS steps=5 by_vblank=5489", out)
        self.assertIn("SOAK_AUDIT: verdict=PASS", out)

    def test_boot_seconds_before_the_first_frame_are_not_a_stall(self) -> None:
        perf = self._write("perf.csv", _perf([(0.0, 0.0)] * 120 + [(28.0, 59.9)] * 30))
        code, out = self._run("--perf", perf)
        self.assertEqual(code, 0, out)
        self.assertIn("ratio=1.000", out)

    def test_a_long_gap_between_presented_seconds_fails(self) -> None:
        seconds = [(28.0, 59.9)] * 20 + [(0.0, 59.9)] * 21 + [(28.0, 59.9)] * 20
        code, out = self._run("--perf", self._write("perf.csv", _perf(seconds)))
        self.assertEqual(code, 1)
        self.assertIn("longest_stall_s=21", out)
        self.assertIn("SOAK_CHECK: presenting FAIL", out)

    def test_a_run_that_never_presents_fails(self) -> None:
        code, out = self._run("--perf", self._write("perf.csv", _perf([(0.0, 0.0)] * 90)))
        self.assertEqual(code, 1)
        self.assertIn("no second presented a frame", out)

    # -- cadence ------------------------------------------------------------
    def test_sustained_low_cadence_fails(self) -> None:
        code, out = self._run("--perf", self._write("perf.csv", _perf([(28.0, 56.0)] * 40)))
        self.assertEqual(code, 1)
        self.assertIn("SOAK_CHECK: cadence FAIL", out)
        self.assertIn("p5_hz=56.00", out)

    def test_cadence_is_judged_on_the_tail_not_on_the_boot_average(self) -> None:
        # 30 slow seconds then 30 at the source rate: the soak window is the tail.
        seconds = [(28.0, 40.0)] * 30 + [(28.0, 59.94)] * 30
        code, out = self._run("--perf", self._write("perf.csv", _perf(seconds)))
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: cadence PASS", out)

    def test_cadence_tail_is_chronological_not_the_best_seconds(self) -> None:
        # Catch-up bursts (61 Hz seconds) early in the run must not be selected as
        # "the tail": the last 30 seconds in time order run at the source rate.
        seconds = [(28.0, 61.0)] * 40 + [(28.0, 59.94)] * 30
        code, out = self._run("--perf", self._write("perf.csv", _perf(seconds)))
        self.assertEqual(code, 0, out)
        self.assertIn("mean_hz=59.94", out)
        self.assertIn("run_mean_hz=60.55", out)

    def test_cadence_skips_when_there_is_not_enough_of_a_run(self) -> None:
        code, out = self._run("--perf", self._write("perf.csv", _perf([(28.0, 59.9)] * 5)))
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: cadence SKIP", out)

    # -- growth -------------------------------------------------------------
    def test_monotonic_memory_growth_fails(self) -> None:
        proc = self._write("proc.csv", _proc([(i * 60, 400_000 + i * 40_000, 400_000, 900)
                                              for i in range(8)]))
        code, out = self._run("--proc", proc)
        self.assertEqual(code, 1)
        self.assertIn("SOAK_CHECK: memory_working_set FAIL", out)
        self.assertIn("SOAK_CHECK: memory_private PASS", out)

    def test_handle_growth_fails(self) -> None:
        proc = self._write("proc.csv", _proc([(i * 60, 400_000, 400_000, 900 + i * 100)
                                              for i in range(8)]))
        code, out = self._run("--proc", proc)
        self.assertEqual(code, 1)
        self.assertIn("SOAK_CHECK: handles FAIL", out)

    def test_a_growth_peak_beyond_the_budget_fails_even_if_it_shrinks_again(self) -> None:
        proc = self._write("proc.csv", _proc([(0, 100_000, 100_000, 100), (60, 101_000, 100_000, 100),
                                              (120, 102_000, 100_000, 100), (180, 103_000, 100_000, 100),
                                              (240, 133_000, 100_000, 100), (300, 104_000, 100_000, 100),
                                              (360, 103_500, 100_000, 100)]))
        code, out = self._run("--proc", proc)
        self.assertEqual(code, 1)
        self.assertIn("SOAK_CHECK: memory_working_set FAIL", out)
        self.assertIn("peak_pct=29.13", out)

    def test_warm_up_samples_are_excluded_from_the_baseline(self) -> None:
        proc = self._write("proc.csv", _proc([(0, 100_000, 100_000, 100), (60, 200_000, 200_000, 100),
                                              (120, 205_000, 205_000, 101), (180, 206_000, 206_000, 101),
                                              (240, 206_500, 206_500, 101)]))
        code, out = self._run("--proc", proc, "--warmup-s", "1")
        self.assertEqual(code, 0, out)
        self.assertIn("working_set_kb_start=200000", out)

    # -- route / fatal / audio ---------------------------------------------
    def test_a_route_that_never_completes_fails(self) -> None:
        stderr = self._write("stderr.log", "ROUTE: reached TITLE at vblank 1104\n")
        code, out = self._run("--stderr", stderr)
        self.assertEqual(code, 1)
        self.assertIn("never reported ROUTE_OK", out)

    def test_no_route_in_the_run_is_a_skip_not_a_pass(self) -> None:
        stderr = self._write("stderr.log", "PERF x\n")
        code, out = self._run("--stderr", stderr)
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: route SKIP no route program in this run", out)

    def test_fatal_markers_fail_the_run(self) -> None:
        stderr = self._write("stderr.log", "PERF x\nROUTE_FAIL: line 3: WAIT MAIN_MENU timed out\n")
        code, out = self._run("--stderr", stderr)
        self.assertEqual(code, 1)
        self.assertIn("SOAK_CHECK: fatal FAIL", out)
        self.assertIn("SOAK_CHECK: route FAIL", out)

    # -- fired compatibility patches (#1274) ----------------------------------
    def test_fired_compat_patches_are_named_but_not_judged(self) -> None:
        stderr = self._write("stderr.log", (
            "COMPAT_PATCH_FIRST_HIT: order=1 id=SCHEDULER_HOOKS:0x08804200:worker thread reuse\n"
            "COMPAT_PATCH_FIRED: order=1 hits=3 id=SCHEDULER_HOOKS:0x08804200:worker thread reuse\n"
            "COMPAT_PATCH_REPORT: fired=1 overflow_hits=0 (title synthetic)\n"))
        code, out = self._run("--stderr", stderr)
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: compat_patches PASS fired=1: "
                      "SCHEDULER_HOOKS:0x08804200:worker thread reuse hits=3", out)
        code, out = self._run("--stderr", stderr, "--compat-counts-only")
        self.assertIn("SOAK_CHECK: compat_patches PASS fired=1\n", out)
        self.assertNotIn("worker thread reuse", out)

    def test_a_run_where_nothing_fired_says_none(self) -> None:
        stderr = self._write("stderr.log", "COMPAT_PATCH_REPORT: fired=0 none (title none)\n")
        code, out = self._run("--stderr", stderr)
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: compat_patches PASS fired=0 none", out)

    def test_a_run_without_its_report_still_names_first_hits(self) -> None:
        stderr = self._write("stderr.log",
                             "COMPAT_PATCH_FIRST_HIT: order=1 id=A:0x00000001:first\n"
                             "COMPAT_PATCH_FIRST_HIT: order=2 id=B:0x00000002:second\n")
        code, out = self._run("--stderr", stderr)
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: compat_patches PASS fired>=2 (no end-of-run report): "
                      "A:0x00000001:first; B:0x00000002:second", out)

    def test_a_log_with_no_report_skips_the_patch_check(self) -> None:
        stderr = self._write("stderr.log", "PERF x\n")
        code, out = self._run("--stderr", stderr)
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: compat_patches SKIP", out)

    def test_no_audio_backend_totals_are_judged(self) -> None:
        good = self._write("good.log", "AUDIOSTAT_HOST: state=active driver=wasapi pushed=1000 "
                                      "underruns=0 overruns=0 backpressure=3 peak_q=1024\n")
        code, out = self._run("--stderr", good, "--audio")
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: audio PASS", out)
        self.assertIn("peak_q=1024", out)

        bad = self._write("bad.log", "AUDIOSTAT_HOST: state=active driver=wasapi pushed=1000 "
                                     "underruns=7 overruns=0 backpressure=3 peak_q=1024\n")
        code, out = self._run("--stderr", bad, "--audio")
        self.assertEqual(code, 1)
        self.assertIn("underruns=7", out)

        none = self._write("none.log", "PERF x\n")
        code, out = self._run("--stderr", none, "--audio")
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: audio SKIP", out)

    def test_host_audio_totals_are_judged_without_a_host_line(self) -> None:
        """The SDL backend prints a per-window duty line and end-of-run push/callback totals
        and NO underrun counter. Dropped frames and a failed callback put are the hard signals
        there, and the missing queue depth is reported as absent rather than invented."""
        good = self._write(
            "sdl.log",
            "AUDIOSTAT_WIN: vbl=327 frames=220500 nonzero=0 duty=0% pushed_total=195072\n"
            "AUDIOSTAT_WIN: vbl=627 frames=220500 nonzero=33043 duty=14% pushed_total=409344\n"
            "AUDIOSTAT_WIN: vbl=927 frames=220500 nonzero=89565 duty=40% pushed_total=622848\n"
            "AUDIOSTAT_PUSH: ch=8 calls=12814 nonzero_calls=12007 frames=9841152 peak=32768 "
            "clamps=0 dropped=0 snaps=262\n"
            "AUDIOSTAT_CB: calls=23312 frames=10280592 nonzero_frames=9213390 "
            "silent_frames=1067202 peak=32768 put_fail=0 play=10280592\n")
        code, out = self._run("--stderr", good, "--audio")
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: audio PASS", out)
        self.assertIn("underruns=n/a", out)
        self.assertIn("underrun_counters=n/a", out)
        self.assertIn("dropped_frames=0", out)
        self.assertIn("windows=3", out)
        self.assertIn("silent_windows_after_first=0", out)

        dropped = self._write(
            "drop.log",
            "AUDIOSTAT_PUSH: ch=8 calls=12814 nonzero_calls=12007 frames=9841152 peak=32768 "
            "clamps=0 dropped=44 snaps=262\n"
            "AUDIOSTAT_CB: calls=23312 frames=10280592 nonzero_frames=9213390 "
            "silent_frames=1067202 peak=32768 put_fail=3 play=10280592\n")
        code, out = self._run("--stderr", dropped, "--audio")
        self.assertEqual(code, 1)
        self.assertIn("dropped_frames=44", out)
        self.assertIn("cb_put_fail=3", out)

    def test_silent_audio_windows_are_reported_as_a_number(self) -> None:
        log = self._write(
            "sil.log",
            "AUDIOSTAT_WIN: vbl=327 frames=220500 nonzero=0 duty=0% pushed_total=195072\n"
            "AUDIOSTAT_WIN: vbl=927 frames=220500 nonzero=0 duty=0% pushed_total=622848\n"
            "AUDIOSTAT_PUSH: ch=8 calls=1 nonzero_calls=0 frames=10 peak=1 clamps=0 dropped=0 "
            "snaps=0\n")
        code, out = self._run("--stderr", log, "--audio")
        self.assertEqual(code, 0, out)
        self.assertIn("silent_windows_after_first=1", out)

    def test_audio_is_not_judled_unless_asked_for(self) -> None:
        stderr = self._write("s.log", "AUDIOSTAT_HOST: state=active driver=wasapi pushed=1 "
                                      "underruns=9 overruns=0 backpressure=0 peak_q=1\n")
        code, out = self._run("--stderr", stderr)
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: audio SKIP not judged", out)
        self.assertIn("SOAK_CHECK: audio_drift SKIP not judged", out)

    # -- audio drift --------------------------------------------------------
    @staticmethod
    def _win(vbl: int, lead_ms: int, queued: int = 4410) -> str:
        return (f"AUDIOSTAT_WIN: vbl={vbl} frames=220500 nonzero=33043 duty=14% "
                f"pushed_total=409344 queued={queued} lead_ms={lead_ms}\n")

    def test_a_bounded_queue_passes_the_drift_check(self) -> None:
        """A queue that rises and falls inside the bound is a working pacing loop."""
        log = self._write("drift_ok.log", "".join([
            self._win(327, 40), self._win(627, 120), self._win(927, 60), self._win(1227, 90)]))
        code, out = self._run("--stderr", log, "--audio")
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: audio_drift PASS", out)
        self.assertIn("lead_peak_ms=120", out)
        self.assertIn("lead_net_ms=50", out)
        self.assertIn("queue_peak_frames=4410", out)

    def test_a_queue_that_only_grows_fails_as_drift(self) -> None:
        log = self._write("drift_grow.log", "".join([
            self._win(327, 10), self._win(627, 60), self._win(927, 180), self._win(1227, 400)]))
        code, out = self._run("--stderr", log, "--audio")
        self.assertEqual(code, 1, out)
        self.assertIn("SOAK_CHECK: audio_drift FAIL", out)
        self.assertIn("rose at every one of 4 windows", out)

    def test_a_queue_past_the_bound_fails_even_without_growth(self) -> None:
        log = self._write("drift_peak.log", "".join([
            self._win(327, 400), self._win(627, 420), self._win(927, 380)]))
        code, out = self._run("--stderr", log, "--audio", "--max-drift-ms", "400")
        self.assertEqual(code, 1, out)
        self.assertIn("peak_lead=420ms > 400ms", out)

    def test_net_growth_is_judged_against_its_own_flag(self) -> None:
        log = self._write("drift_net.log", "".join([
            self._win(327, 20), self._win(627, 40), self._win(927, 35), self._win(1227, 80)]))
        self.assertEqual(self._run("--stderr", log, "--audio")[0], 0)
        code, out = self._run("--stderr", log, "--audio", "--max-drift-net-ms", "10")
        self.assertEqual(code, 1, out)
        self.assertIn("net_growth=60ms > 10ms", out)

    def test_a_missing_queue_reading_skips_the_drift_check(self) -> None:
        """No queue depth is absence of a measurement, never a passing zero."""
        log = self._write("drift_absent.log",
                          "AUDIOSTAT_HOST: state=unavailable driver=none pushed=0 underruns=0 "
                          "overruns=0 backpressure=0 peak_q=0 queued=-1 lead_ms=-1\n")
        code, out = self._run("--stderr", log, "--audio")
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: audio_drift SKIP", out)

        old = self._write("drift_old.log",
                          "AUDIOSTAT_HOST: state=active driver=wasapi pushed=1000 underruns=0 "
                          "overruns=0 backpressure=0 peak_q=1024\n")
        code, out = self._run("--stderr", old, "--audio")
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: audio_drift SKIP", out)

    def test_the_per_channel_backends_single_figure_is_judged(self) -> None:
        log = self._write("host_drift.log",
                          "AUDIOSTAT_HOST: state=active driver=wasapi pushed=1000 underruns=0 "
                          "overruns=0 backpressure=3 peak_q=1024 queued=4410 lead_ms=100\n")
        code, out = self._run("--stderr", log, "--audio")
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: audio_drift PASS", out)
        self.assertIn("samples=1", out)
        self.assertIn("lead_peak_ms=100", out)

    def test_each_public_emitter_prints_the_fields_this_parser_reads(self) -> None:
        """The emitters' own format strings, not a copy of them.

        A drift number nobody can parse is the same as no drift number, so the format each
        public source prints is read out of that source and fed to this module's patterns.
        Renaming a field in C without teaching the audit fails here rather than in a soak.
        """
        sys.path.insert(0, str(ROOT / "tools"))
        import soak_audit

        # A run of the other backend's shape (AUDIOSTAT_WIN, one reading per ~5 s) is read
        # the same way; that source is a private backend overlay and is not this tree's to pin.
        self.assertEqual(soak_audit.lead_series(self._win(327, 100)), [100])
        self.assertEqual(soak_audit.lead_series(self._win(627, 40)), [40])

        per_ch = (ROOT / "src" / "rt" / "audio_sdl3.c").read_text(encoding="utf-8")
        host_fmt = self._format_for(per_ch, "AUDIOSTAT_HOST: state=%s driver=%s pushed=%llu")
        self.assertIn("queued=%d", host_fmt)
        self.assertIn("lead_ms=%ld", host_fmt)
        self.assertIn("pause_enters=%llu", host_fmt)
        host_line = self._as_python_format(host_fmt) % ("active", "wasapi", 1000, 0, 0, 3,
                                                        2, 480, 0, 1024, 4410, 100)
        self.assertRegex(host_line, soak_audit.AUDIOSTAT_HOST)
        self.assertEqual(soak_audit.lead_series(host_line), [100])

    def test_the_runtime_s_own_drift_line_is_read_too(self) -> None:
        """AUDIOSTAT_LEAD is the one emitter every build links, mixer or not."""
        sys.path.insert(0, str(ROOT / "tools"))
        import soak_audit

        hle = hle_sources.text()
        fmt = self._format_for(hle, "AUDIOSTAT_LEAD: vbl=%u ch=%u outputs=%lu")
        self.assertIn("queued=%d", fmt)
        self.assertIn("lead_ms=%ld", fmt)
        line = self._as_python_format(fmt) % (300, 3, 12, 8820, 200)
        self.assertEqual(soak_audit.lead_series(line), [200])
        unmeasured = self._as_python_format(fmt) % (600, 0, 9, -1, -1)
        self.assertEqual(soak_audit.lead_series(unmeasured), [])
        mixed = line + self._as_python_format(fmt) % (900, 0, 9, -1, -1) + unmeasured
        self.assertEqual(soak_audit.lead_series(mixed), [200],
                         "an unmeasured window is dropped, the measured ones keep their order")

    @staticmethod
    def _as_python_format(fmt: str) -> str:
        """A C printf format in the subset Python's % operator understands.

        Only the conversions these two lines use appear: %s, %u, %d, %ld, %llu and %%. A
        literal %% is parked first, so narrowing %lu to %d cannot turn it into a conversion;
        it is restored as %%, which is how both formats spell a literal percent sign.
        """
        parked = fmt.replace("%%", "\\x00")
        for c in ("%llu", "%lu", "%ld"):
            parked = parked.replace(c, "%d")
        return parked.replace("\\x00", "%%")

    @staticmethod
    def _format_for(source: str, marker: str) -> str:
        """The printf format a C source uses for the telemetry line containing ``marker``.

        A C format is written as adjacent string literals, so the pieces are joined from the
        literal that opens before the marker through every literal that follows it in the same
        call. The marker may name only part of the first literal.
        """
        at = source.index(marker)
        literal = source.rindex('"', 0, at)
        parts: list[str] = []
        while True:
            end = source.index('"', literal + 1)
            parts.append(source[literal + 1:end])
            rest = source[end + 1:]
            stripped = rest.lstrip()
            if stripped.startswith('"'):
                literal = end + 1 + (len(rest) - len(stripped))
                continue
            break
        return "".join(parts)

    # -- inputs -------------------------------------------------------------
    def test_missing_inputs_skip_with_a_reason_and_never_pass_silently(self) -> None:
        """FAILING-BEFORE PROOF: with nothing measured the audit used to print
        verdict=PASS and exit 0."""
        code, out = self._run()
        # Nothing was judged: the verdict is SKIP with its own exit status, never a pass.
        self.assertEqual(code, 77, out)
        self.assertNotIn("verdict=FAIL", out)
        self.assertNotIn("verdict=PASS", out)
        for name in ("presenting", "cadence", "memory_working_set", "handles", "fatal", "route",
                     "compat_patches"):
            self.assertIn(f"SOAK_CHECK: {name} SKIP", out)
        self.assertIn("SOAK_AUDIT: verdict=SKIP", out)

        # Too short a perf.csv for a cadence sample and no other input: nothing judged
        # except presenting, which passes, so the run is a PASS on that one assertion.
        perf = self._write("perf.csv", _perf([(28.0, 59.9)] * 5))
        code, out = self._run("--perf", perf)
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_AUDIT: verdict=PASS", out)

    def test_all_skip_json_verdict_is_skip(self) -> None:
        code, out = self._run("--json")
        self.assertEqual(code, 77, out)
        self.assertIn('"verdict": "SKIP"', out)

    def test_a_reported_only_check_is_not_a_judged_pass(self) -> None:
        """compat_patches reports and never judges, so on its own it is not a PASS."""
        sys.path.insert(0, str(ROOT / "tools"))
        import soak_audit

        report = soak_audit.Report()
        report.add("compat_patches", True, "fired=0 none")
        report.add("presenting", None, "no perf.csv given")
        self.assertEqual(report.verdict(), "SKIP")
        self.assertEqual(report.exit_status(), 77)
        self.assertIn('"verdict": "SKIP"', report.as_json())
        report.add("fatal", True, "no fatal marker")
        self.assertEqual((report.verdict(), report.exit_status()), ("PASS", 0))
        report.add("route", False, "never reported ROUTE_OK")
        self.assertEqual((report.verdict(), report.exit_status()), ("FAIL", 1))

    def test_counts_only_keeps_the_raw_fatal_line_out_of_the_summary(self) -> None:
        """FAILING-BEFORE PROOF: a fatal marker line can carry a host path; the
        public-summary mode printed its first 120 characters."""
        stderr = self._write("stderr.log",
                             "[vfpu_tables] FATAL: cannot open /opt/nakagawa/vfpu/sin.bin\n"
                             "ROUTE_FAIL: line 3: WAIT MAIN_MENU timed out\n")
        code, out = self._run("--stderr", stderr, "--compat-counts-only")
        self.assertEqual(code, 1, out)
        self.assertIn("SOAK_CHECK: fatal FAIL markers=2 kinds=FATAL,ROUTE_FAIL", out)
        self.assertNotIn("/opt/nakagawa", out)
        self.assertNotIn("MAIN_MENU", out)
        code, out = self._run("--stderr", stderr)
        self.assertEqual(code, 1, out)
        self.assertIn("SOAK_CHECK: fatal FAIL markers=2 first='ROUTE_FAIL: line 3", out)

    def test_json_output_carries_the_same_verdict(self) -> None:
        perf = self._write("perf.csv", _perf([(28.0, 40.0)] * 40))
        code, out = self._run("--perf", perf, "--json")
        self.assertEqual(code, 1)
        self.assertIn('"verdict": "FAIL"', out)

    def test_a_row_with_a_non_numeric_value_does_not_crash_the_audit(self) -> None:
        perf = self._write("perf.csv", PERF_HEADER + "0,1000.0,28.0,33.0,n/a\n1,1000.0,28.0,33.0,59.9\n")
        code, out = self._run("--perf", perf)
        self.assertEqual(code, 0, out)

    def test_stderr_log_streams_in_bounded_line_reads(self) -> None:
        import argparse
        from unittest import mock

        sys.path.insert(0, str(ROOT / "tools"))
        import soak_audit

        limit = 160
        overlong_noise = "NOISE " + ("x" * (limit * 3))
        exact_line = "ROUTE_OK: 5 steps completed by vblank 5489".ljust(limit, " ")
        log_body = (
            f"{overlong_noise}\n"
            f"{exact_line}\n"
            "COMPAT_PATCH_REPORT: fired=0 none\n"
            "AUDIOSTAT_HOST: state=playing driver=wasapi pushed=100 underruns=0 overruns=0 "
            "backpressure=0 peak_q=256 queued=128 lead_ms=40\n"
        )
        stderr_path = Path(self._write("streamed.log", log_body))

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
            if path_self.resolve() == stderr_path.resolve():
                return RecordingHandle(cast(TextIO, handle))
            return handle

        ns = argparse.Namespace(
            perf=None, proc=None, stderr=str(stderr_path),
            min_presenting=0.95, max_stall_s=20.0, min_hz=59.5, cadence_tail_s=30,
            max_growth_pct=20.0, warmup_s=3, max_underruns=0, max_drift_ms=500,
            max_drift_net_ms=250, audio=True, compat_counts_only=False, json=False,
        )
        # create=True: a reader without the limit fails on its unbounded read below, not on this patch.
        with mock.patch.object(soak_audit, "MAX_LINE_CHARS", limit, create=True), \
                mock.patch.object(Path, "open", wrapped_open):
            report = soak_audit.audit(ns)

        self.assertFalse(read_called, "stderr log must stream line by line, never via whole-file read()")
        self.assertTrue(readline_sizes)
        self.assertTrue(all(size == limit + 1 for size in readline_sizes), readline_sizes)
        rendered = report.render()
        self.assertIn("SOAK_CHECK: route PASS steps=5 by_vblank=5489", rendered)
        self.assertIn("SOAK_CHECK: compat_patches PASS fired=0 none", rendered)
        self.assertIn("SOAK_CHECK: audio PASS", rendered)
        self.assertIn("SOAK_CHECK: audio_drift PASS", rendered)
        self.assertIn("SOAK_AUDIT: verdict=PASS", rendered)

    def test_overlong_line_late_fatal_marker_fails(self) -> None:
        late_fatal = self._write("late_fatal.log", ("x" * 5000) + " FATAL: late crash\n")
        code, out = self._run("--stderr", late_fatal)
        self.assertEqual(code, 1, out)
        self.assertIn("SOAK_CHECK: fatal FAIL", out)

    def test_overlong_line_fatal_straddling_piece_boundary_fails(self) -> None:
        split_fatal = self._write("split_fatal.log", ("x" * 4094) + "FATAL: boundary crash\n")
        code, out = self._run("--stderr", split_fatal)
        self.assertEqual(code, 1, out)
        self.assertIn("SOAK_CHECK: fatal FAIL", out)

    def test_overlong_line_late_audiostat_host_underrun_fails(self) -> None:
        late_audio = self._write(
            "late_audio.log",
            ("x" * 5000)
            + " AUDIOSTAT_HOST: state=playing driver=wasapi pushed=100 underruns=9 overruns=0 "
            "backpressure=0 peak_q=256 queued=128 lead_ms=40\n",
        )
        code, out = self._run("--stderr", late_audio, "--audio")
        self.assertEqual(code, 1, out)
        self.assertIn("SOAK_CHECK: audio FAIL", out)
        self.assertIn("underruns=9", out)

    def test_overlong_line_late_route_ok_passes_and_anchored_stays_on_first_piece(self) -> None:
        late_route = self._write(
            "late_route.log",
            "ROUTE: starting\n"
            + ("x" * 5000)
            + " ROUTE_OK: 5 steps completed by vblank 5489\n",
        )
        code, out = self._run("--stderr", late_route)
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: route PASS steps=5 by_vblank=5489", out)

        anchored_only = self._write("anchored_only.log", ("x" * 4097) + "ROUTE: not-at-col-0\n")
        code, out = self._run("--stderr", anchored_only)
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: route SKIP no route program in this run", out)

    # The stderr scanner reads an overlong line in pieces of MAX_LINE_CHARS + 1 characters and
    # starts each later piece with the last LINE_CARRY_CHARS characters of the one before.
    _PIECE = 4097
    _CARRY = 256
    _WIN_BASE = "AUDIOSTAT_WIN: vbl=600 frames=100 nonzero=100 duty=50% pushed_total=5000"
    _WIN_TAIL = " queued=128 lead_ms=40"

    def test_overlong_line_audiostat_win_tail_straddling_piece_boundary_counts_once(self) -> None:
        """FAILING-BEFORE PROOF (#3281): the row's base matched in the first piece and the whole
        row matched again in the carried text, so the detail said windows=2."""
        cut = len(" queued=12")
        lead = "x" * (self._PIECE - len(self._WIN_BASE) - cut)
        log = self._write("win_tail_split.log", lead + self._WIN_BASE + self._WIN_TAIL + "\n")
        code, out = self._run("--stderr", log, "--audio")
        self.assertEqual(code, 0, out)
        self.assertIn("windows=1 duty_mean=50.0%", out)
        self.assertIn("SOAK_CHECK: audio_drift PASS", out)

    def test_overlong_line_row_wholly_in_carried_text_counts_once(self) -> None:
        """A row that ends inside the carried text is judged with the next piece, once."""
        row = self._WIN_BASE + self._WIN_TAIL
        lead = "x" * (self._PIECE - self._CARRY + 20)
        log = self._write("win_in_carry.log", lead + row + ("y" * 200) + "\n")
        code, out = self._run("--stderr", log, "--audio")
        self.assertEqual(code, 0, out)
        self.assertIn("windows=1 duty_mean=50.0%", out)

    def test_overlong_line_anchored_markers_look_only_at_the_first_piece(self) -> None:
        """A marker that starts exactly where the carried text begins opens the next piece, but it
        is not at the start of its line, so the anchored checks must not see it."""
        lead = "x" * (self._PIECE - self._CARRY)
        filler = "z" * 400
        log = self._write(
            "anchored_in_carry.log",
            lead + "ROUTE: mid-line" + filler + "\n"
            + lead + "COMPAT_PATCH_REPORT: fired=7" + filler + "\n"
            + lead + "COMPAT_PATCH_FIRST_HIT: order=1 id=mid-line" + filler + "\n",
        )
        code, out = self._run("--stderr", log)
        self.assertEqual(code, 0, out)
        self.assertIn("SOAK_CHECK: route SKIP no route program in this run", out)
        self.assertIn("SOAK_CHECK: compat_patches SKIP", out)

    _HOST_NO_TAIL = ("AUDIOSTAT_HOST: state=playing driver=wasapi pushed=100 underruns=0 overruns=0 "
                     "backpressure=0 peak_q=256")

    def test_overlong_line_drift_match_ending_in_carried_text_counts_once(self) -> None:
        """FAILING-BEFORE PROOF (#3376 review): the lazy AUDIOSTAT_DRIFT match from a tail-less
        HOST row before the carried text ran on to the tail of a WIN row inside it, and the WIN
        row matched again in the next piece, so the drift detail said samples=2 for one reading."""
        lead = "x" * 3781
        row = self._HOST_NO_TAIL + " " + self._WIN_BASE + self._WIN_TAIL
        win_start = len(lead) + len(self._HOST_NO_TAIL) + 1
        self.assertGreaterEqual(win_start, self._PIECE - self._CARRY)  # WIN starts in the carried text
        log = self._write("drift_into_carry.log", lead + row + ("y" * 300) + "\n")
        code, out = self._run("--stderr", log, "--audio")
        self.assertIn("SOAK_CHECK: audio_drift PASS samples=1 lead_start_ms=40", out)
        self.assertIn("windows=1 duty_mean=50.0%", out)

    def _render_in_process(self, log: Path, max_line_chars: int, carry_chars: int = 256) -> str:
        import argparse
        from unittest import mock

        sys.path.insert(0, str(ROOT / "tools"))
        import soak_audit

        ns = argparse.Namespace(
            perf=None, proc=None, stderr=str(log),
            min_presenting=0.95, max_stall_s=20.0, min_hz=59.5, cadence_tail_s=30,
            max_growth_pct=20.0, warmup_s=3, max_underruns=0, max_drift_ms=500,
            max_drift_net_ms=250, audio=True, compat_counts_only=False, json=False,
        )
        with mock.patch.object(soak_audit, "MAX_LINE_CHARS", max_line_chars, create=True), \
                mock.patch.object(soak_audit, "LINE_CARRY_CHARS", carry_chars, create=True):
            rendered: str = soak_audit.audit(ns).render()
        return rendered

    # A drift reading whose row is longer than the carried text: a tail-less HOST row, then text,
    # then the queued=... lead_ms=... tail that the lazy AUDIOSTAT_DRIFT reaches from it.
    _LONG_DRIFT = _HOST_NO_TAIL + " " + ("z" * 400) + " queued=128 lead_ms=405 end"

    def test_piece_reads_of_every_size_match_whole_line_reads(self) -> None:
        """Reading a line in pieces gives the same report as reading it whole, for every pattern
        the reader counts, with a piece boundary at every character offset of the marker rows,
        rows longer than the carried text included."""
        rows = " ".join((
            self._HOST_NO_TAIL,
            self._WIN_BASE + self._WIN_TAIL,
            self._HOST_NO_TAIL + " queued=96 lead_ms=30",
            "AUDIOSTAT_PUSH: ch=0 calls=10 nonzero_calls=10 frames=640 peak=64 clamps=0 dropped=0 snaps=0",
            "AUDIOSTAT_CB: calls=10 frames=640 nonzero_frames=640 silent_frames=0 peak=64 put_fail=0 play=1",
            "AUDIOSTAT_LEAD: window=1 queued=64 lead_ms=20",
            self._LONG_DRIFT,
            self._WIN_BASE.replace("vbl=600", "vbl=1200"),
            "ROUTE_OK: 5 steps completed by vblank 5489",
        ))
        lead = "x" * 600
        self.assertLess(len(self._LONG_DRIFT), len(lead))  # within MAX_LINE_CHARS at every size below
        log = Path(self._write(
            "pieces.log",
            "ROUTE: start\nCOMPAT_PATCH_REPORT: fired=0 none\n" + lead + rows + ("y" * 300) + "\n",
        ))
        whole = self._render_in_process(log, 1 << 20)
        whole_groups = self._groups_in_pieces(log, 1 << 20)
        self.assertIn("samples=4 lead_start_ms=40", whole)
        self.assertIn("lead_peak_ms=405", whole)
        self.assertIn("windows=2", whole)
        self.assertIn("route PASS steps=5", whole)
        # The first boundary falls after max_line_chars + 1 characters of the line.
        for max_line_chars in range(len(lead) - 3, len(lead) + len(rows) + 2):
            with self.subTest(max_line_chars=max_line_chars):
                self.assertEqual(self._render_in_process(log, max_line_chars), whole)
                self.assertEqual(self._groups_in_pieces(log, max_line_chars), whole_groups)

    def _groups_in_pieces(self, log: Path, max_line_chars: int, carry_chars: int = 256,
                          piece_lengths: list[int] | None = None) -> dict[str, list[tuple[str, ...]]]:
        """Every unanchored pattern's matches, with their groups, as the piece reader judges them."""
        from unittest import mock

        sys.path.insert(0, str(ROOT / "tools"))
        import soak_audit

        patterns = (soak_audit.ROUTE_OK, soak_audit.AUDIOSTAT_HOST, soak_audit.AUDIOSTAT_PUSH,
                    soak_audit.AUDIOSTAT_CB, soak_audit.AUDIOSTAT_WIN, soak_audit.AUDIOSTAT_DRIFT)
        found: dict[str, list[tuple[str, ...]]] = {p.pattern: [] for p in patterns}
        state = soak_audit._LineState()
        with mock.patch.object(soak_audit, "MAX_LINE_CHARS", max_line_chars, create=True), \
                mock.patch.object(soak_audit, "LINE_CARRY_CHARS", carry_chars, create=True):
            for piece, _head, _first, is_final, _offset, carry_limit in \
                    soak_audit._iter_log_pieces(log, state):
                if piece_lengths is not None:
                    piece_lengths.append(len(piece))
                for pattern in patterns:
                    found[pattern.pattern].extend(
                        match.groups("") for match in soak_audit._find_piece_matches(
                            pattern, piece, is_final, carry_limit, state))
        return found

    def _long_drift_log(self, name: str, lead: str = "x" * 1000) -> tuple[Path, int]:
        line = lead + self._LONG_DRIFT + ("y" * 300)
        return Path(self._write(name, line + "\n")), line.index("lead_ms=405") + len("lead_ms=")

    def test_overlong_line_match_cut_at_the_boundary_is_carried_whole(self) -> None:
        """The boundary cuts lead_ms=405 after its 4. The match runs to the end of the piece, so
        the next piece starts at its row and reads 405, once (d059f18e read 4, e55c3788 nothing)."""
        log, four = self._long_drift_log("cut_number.log")
        rendered = self._render_in_process(log, four)  # the first piece ends just after the 4
        self.assertIn("audio_drift PASS samples=1 lead_start_ms=405", rendered)

    def test_overlong_line_marker_with_no_match_yet_is_carried(self) -> None:
        """The boundary cuts the tail inside "queued", so the piece holds no match at all; the
        row's marker is still carried and the next piece reads the reading whole."""
        log, four = self._long_drift_log("cut_tail.log")
        queued = four - len("queued=128 lead_ms=")
        rendered = self._render_in_process(log, queued + 2)  # the first piece ends after "que"
        self.assertIn("audio_drift PASS samples=1 lead_start_ms=405", rendered)

    def test_overlong_line_match_longer_than_the_cap_is_never_cut(self) -> None:
        """A match longer than MAX_LINE_CHARS + LINE_CARRY_CHARS cannot be carried whole. It may go
        uncounted, but it is never counted with a cut number, at any boundary."""
        max_line_chars = 300
        prefix, tail = self._HOST_NO_TAIL + " ", " queued=128 lead_ms="
        # The second piece, all of the first plus 301 characters, ends just after the 4 of 405;
        # the row then starts more than MAX_LINE_CHARS + LINE_CARRY_CHARS before that end.
        fill = 2 * (max_line_chars + 1) - 1 - len(prefix) - len(tail)
        self.assertGreater(2 * (max_line_chars + 1), max_line_chars + self._CARRY)
        log = Path(self._write("past_cap.log",
                               prefix + "z" * fill + tail + "405 end" + "y" * 300 + "\n"))
        whole = self._groups_in_pieces(log, 1 << 20)[self._drift_pattern()]
        self.assertEqual(whole, [("128", "405")])
        self.assertEqual(self._groups_in_pieces(log, max_line_chars)[self._drift_pattern()], [])
        for size in range(self._CARRY, 2 * max_line_chars):
            with self.subTest(max_line_chars=size):
                for reading in self._groups_in_pieces(log, size)[self._drift_pattern()]:
                    self.assertIn(reading, whole)

    def test_overlong_line_carry_never_grows_past_the_cap(self) -> None:
        """A marker that never completes a match is carried at most MAX_LINE_CHARS +
        LINE_CARRY_CHARS characters, so no piece is longer than that plus one read."""
        log = Path(self._write("open_marker.log", "AUDIOSTAT_CB: broken " + ("x" * 5000) + "\n"))
        lengths: list[int] = []
        self._groups_in_pieces(log, 300, piece_lengths=lengths)
        self.assertGreater(len(lengths), 5)
        self.assertEqual(max(lengths), 300 + self._CARRY + 301)

    def test_overlong_line_match_ending_in_the_carried_text_is_judged_in_the_next_piece(self) -> None:
        """A match that ends one character inside the carried text is judged with the next piece,
        which sees its whole tail; one that ends where the carried text begins is judged here.
        The first case uses a carried text shorter than the row's tail, so judged a piece early
        the row would lose its queued=... lead_ms=... tail."""
        row = self._WIN_BASE + self._WIN_TAIL
        max_line_chars = 600
        piece = max_line_chars + 1
        short_carry = len(self._WIN_TAIL) - 2
        one_inside = Path(self._write(
            "one_inside.log",
            "x" * (piece - short_carry + 1 - len(self._WIN_BASE)) + row + ("y" * 200) + "\n"))
        whole = self._groups_in_pieces(one_inside, 1 << 20)
        self.assertEqual(whole[self._win_pattern()], [("600", "100", "100", "50", "5000", "128", "40")])
        self.assertEqual(self._groups_in_pieces(one_inside, max_line_chars, short_carry), whole)
        at_carry = Path(self._write(
            "at_carry.log", "x" * (piece - self._CARRY - len(row)) + row + ("y" * 300) + "\n"))
        whole = self._groups_in_pieces(at_carry, 1 << 20)
        self.assertEqual(len(whole[self._win_pattern()]), 1)
        self.assertEqual(self._groups_in_pieces(at_carry, max_line_chars), whole)

    @staticmethod
    def _win_pattern() -> str:
        sys.path.insert(0, str(ROOT / "tools"))
        import soak_audit

        pattern: str = soak_audit.AUDIOSTAT_WIN.pattern
        return pattern

    @staticmethod
    def _drift_pattern() -> str:
        sys.path.insert(0, str(ROOT / "tools"))
        import soak_audit

        pattern: str = soak_audit.AUDIOSTAT_DRIFT.pattern
        return pattern


if __name__ == "__main__":
    unittest.main()
