#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Synthetic regressions for tools/perf_attribution.py.

Every input is generated here. The source pins read the emitter's own printf literals in
src/rt/hle.c and src/rt/perf.c and render them with synthetic values, so a format change in the
runtime fails this module rather than silently changing what the report means.
"""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from itertools import pairwise
from pathlib import Path
from typing import Any, cast
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import hle_sources  # noqa: E402

try:
    import perf_attribution
except ModuleNotFoundError:
    from tools import perf_attribution

ROOT = Path(__file__).resolve().parent.parent
TOOL = ROOT / "tools" / "perf_attribution.py"
BUF_A = 0x04000000
BUF_B = 0x04044000


def summary_doc(*, wall_ns: int = 10_000_000_000, guest_ns: int = 6_000_000_000,
                aot_ns: int = 3_000_000_000, ge_cpu_ns: int = 1_000_000_000,
                vblank_count: int = 600, presents: int = 60) -> dict[str, Any]:
    """A nakagawa-perf-v1 document that passes perf_summary_diff.validate_summary."""
    return {
        "schema": "nakagawa-perf-v1",
        "build": {"aot_instruction_hook": False},
        "wall_ns": wall_ns,
        "interval_count": 10,
        "vblanks": {"count": vblank_count, "presents": presents, "present_skips": 0},
        "guest": {"ns": guest_ns, "idle_ns": 0, "aot_ns": aot_ns, "aot_calls": 1,
                  "aot_instruction_count": None, "interpreter_ns": 0, "interpreter_calls": 0,
                  "interpreter_instructions": 0},
        "transitions": {"aot_to_interpreter_count": 0, "interpreter_to_aot_count": 0,
                        "top_pcs": {"aot_to_interpreter": [], "interpreter_to_aot": []}},
        "scheduler": {"running_ns": 0, "runnable_ns": 0, "blocked_ns": 0, "idle_ns": 0,
                      "context_switches": 0, "blocked_transitions": 0, "wake_transitions": 0},
        "vfpu": {"ns": 0, "count": 0, "interpreter_count": 0, "aot_instruction_count": 0,
                 "interpreter_ns": 0, "aot_ns": 0, "errors": 0,
                 "families": {"load": 0, "store": 0, "arithmetic": 0, "prefix": 0, "other": 0}},
        "ge": {"cpu_ns": ge_cpu_ns, "cpu_calls": 1, "transform_sample_ns": 0, "primitive_ns": 0,
               "submits": 0, "waits": 0, "wait_ns": 0, "present_submits": 0, "present_waits": 0,
               "present_wait_ns": 0},
        "vulkan": {"submit_ns": 0, "submits": 0, "wait_ns": 0, "waits": 0, "readback_ns": 0,
                   "readbacks": 0, "readback_bytes": 0, "pipeline_creation_ns": 0,
                   "pipeline_creations": 0},
        "textures": {"decode_ns": 0, "decodes": 0, "decoded_bytes": 0, "cache_hits": 0,
                     "cache_misses": 0},
        "storage": {"iso_read_ns": 0, "iso_reads": 0, "iso_read_bytes": 0, "iso_failures": 0,
                    "vfs_read_ns": 0, "vfs_reads": 0, "vfs_read_bytes": 0, "vfs_failures": 0},
        "media": {"h264_decode_ns": 0, "h264_decodes": 0, "h264_failures": 0,
                  "atrac_decode_ns": 0, "atrac_decodes": 0, "atrac_failures": 0},
        "audio": {"mix_ns": 0, "mix_calls": 0, "output_ns": 0, "output_calls": 0,
                  "output_frames": 0},
        "boundaries": [],
    }


def present_line(f: int, buf: int, fmt: int = 3, stride: int = 512) -> str:
    return f"HOST_PRESENT_SUBMITTED f={f} buf=0x{buf:08x} fmt={fmt} stride={stride}"


def perf_line(wall_ms: float, cpu_ms: float, *, vblank_total: int = 0) -> str:
    """A PERF line in the key order report_if_due prints (src/rt/perf.c)."""
    return (f"PERF vblank_total={vblank_total} wall_ms={wall_ms:.3f} fps=59.940 frame_ms=16.680 "
            f"vblank_hz=59.940 cpu_ms={cpu_ms:.3f} ge_wait_ms=0.000 present_ms=0.000 "
            "idle_ms=0.000 submits=0 ge_submits=0 present_submits=0 waits=0 readback_waits=0 "
            "present_skips=0 present_wait_ms=0.000 target30=yes")


def attrib_line(aot_ms: float, ge_cpu_ms: float) -> str:
    """A PERF_ATTRIB line in the key order report_if_due prints (src/rt/perf.c)."""
    return (f"PERF_ATTRIB aot_ms={aot_ms:.3f} aot_calls=0 aot_instructions=0 interp_ms=0.000 "
            "interp_calls=0 interp_instructions=0 aot_to_interp=0 interp_to_aot=0 vfpu_ms=0.000 "
            f"ge_cpu_ms={ge_cpu_ms:.3f} vk_submit_ms=0.000 vk_wait_ms=0.000 "
            "texture_decode_ms=0.000 iso_read_ms=0.000 vfs_read_ms=0.000 h264_ms=0.000 "
            "atrac_ms=0.000 mix_ms=0.000 output_ms=0.000")


def write_log(directory: Path, lines: list[str], name: str = "stderr.log") -> Path:
    path = directory / name
    path.write_text("".join(f"{line}\n" for line in lines), encoding="utf-8")
    return path


def write_summary(directory: Path, doc: dict[str, Any], name: str = "perf.json") -> Path:
    path = directory / name
    path.write_text(json.dumps(doc), encoding="utf-8")
    return path


def alternating_frames(f_values: list[int]) -> list[str]:
    """One present per f, with a different buf each time, so every present is a new frame."""
    return [present_line(f, BUF_A if index % 2 == 0 else BUF_B) for index, f in enumerate(f_values)]


def analyze_lines(lines: list[str], doc: dict[str, Any] | None = None) -> dict[str, Any]:
    with tempfile.TemporaryDirectory() as scratch:
        directory = Path(scratch)
        perf = write_summary(directory, doc if doc is not None else summary_doc())
        log = write_log(directory, lines)
        returned: dict[str, Any] = perf_attribution.analyze(perf, log)
        return returned


def run_cli(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run([sys.executable, str(TOOL), *args], check=False, capture_output=True,
                          text=True, cwd=ROOT)


def c_literal_run(source: str, start_marker: str) -> str:
    """Concatenate the adjacent C string literals that begin at ``start_marker``."""
    start = source.index(start_marker)
    literal = re.compile(r'\s*"((?:[^"\\\n]|\\.)*)"')
    parts: list[str] = []
    position = start
    while True:
        match = literal.match(source, position)
        if match is None:
            break
        parts.append(match.group(1))
        position = match.end()
    return "".join(parts)


SAMPLE_VALUES = {"%llu": "7", "%u": "12", "%08x": "04000000", "%.3f": "1.500", "%s": "yes", "%d": "3"}


def render_c_format(literal: str) -> str:
    """Render a C printf format with sample values, the way the emitter would fill it."""
    text = literal.replace("\\n", "")
    for conversion in ("%llu", "%08x", "%.3f", "%u", "%s", "%d"):
        text = text.replace(conversion, SAMPLE_VALUES[conversion])
    return text


class TestPresentStream(unittest.TestCase):
    def test_flips_and_re_presents_on_a_known_sequence(self) -> None:
        bufs = [BUF_A, BUF_A, BUF_B, BUF_B, BUF_B, BUF_A]
        lines = [present_line(index, buf) for index, buf in enumerate(bufs)]
        result = analyze_lines(lines)
        self.assertEqual(result["presents"]["well_formed"], 6)
        self.assertEqual(result["presents"]["new_frames"], 3)
        self.assertEqual(result["presents"]["re_presents"], 3)
        self.assertEqual(result["presents"]["malformed_lines"], 0)

    def test_first_present_is_a_new_frame_with_no_interval(self) -> None:
        result = analyze_lines([present_line(42, BUF_A)])
        self.assertEqual(result["presents"]["new_frames"], 1)
        self.assertEqual(result["presents"]["re_presents"], 0)
        self.assertEqual(result["presents"]["first_f"], 42)
        stats = result["vblank_intervals"]
        self.assertEqual(stats["intervals"], 0)
        self.assertIsNone(stats["median"])
        self.assertIsNone(stats["implied_fps_median"])

    def test_empty_log_reports_zeros_and_no_statistics(self) -> None:
        result = analyze_lines([])
        self.assertEqual(result["log"]["lines"], 0)
        self.assertEqual(result["presents"]["new_frames"], 0)
        self.assertEqual(result["presents"]["first_f"], None)
        self.assertIsNone(result["vblank_intervals"]["median"])
        self.assertIsNone(result["cost_share"]["cpu"]["share"])
        warnings = " ".join(result["warnings"])
        self.assertIn("SR_PRESENT_TRACE=1", warnings)
        self.assertIn("SR_PERF=1", warnings)

    def test_malformed_host_lines_are_counted_and_not_skipped(self) -> None:
        lines = [
            present_line(1, BUF_A),
            "HOST_PRESENT_SUBMITTED nonsense",
            "HOST_PRESENT_SUBMITTED f=2 buf=0x0400000 fmt=3 stride=512",
            "HOST_PRESENT_SUBMITTED f=3 buf=0x04000000 fmt=9 stride=512",
            "HOST_PRESENT_SUBMITTED f=4 buf=0x04000000 fmt=3 stride=0",
            "HOST_PRESENT_SUBMITTED f=5 buf=0x00000000 fmt=3 stride=512",
            "HOST_PRESENT_SUBMITTED f=4294967296 buf=0x04000000 fmt=3 stride=512",
            present_line(6, BUF_B) + " trailing",
            present_line(7, BUF_B),
        ]
        result = analyze_lines(lines)
        self.assertEqual(result["presents"]["well_formed"], 2)
        self.assertEqual(result["presents"]["malformed_lines"], 7)
        self.assertEqual(result["presents"]["new_frames"], 2)
        self.assertEqual(result["presents"]["re_presents"], 0)
        self.assertIn("line 2:", " ".join(result["warnings"]))
        self.assertIn("malformed HOST_PRESENT_SUBMITTED", " ".join(result["warnings"]))

    def test_uppercase_hex_buffer_is_accepted_and_compared_as_a_number(self) -> None:
        lines = ["HOST_PRESENT_SUBMITTED f=1 buf=0x0400ABCD fmt=3 stride=512",
                 "HOST_PRESENT_SUBMITTED f=2 buf=0x0400abcd fmt=3 stride=512"]
        result = analyze_lines(lines)
        self.assertEqual(result["presents"]["well_formed"], 2)
        self.assertEqual(result["presents"]["re_presents"], 1)

    def test_lines_without_a_read_tag_are_ignored_and_counted(self) -> None:
        lines = [
            "PERF enabled: 1 Hz aggregate telemetry",
            "DISPLAY_PRESENT: refusing invalid span addr=0x04000000 stride=0 fmt=3",
            "PERF_ATTRIB vblank_late total=1 lost_ms=2 masked_periods=0",
            "BOOT_EVENT phase=frame_present backend=offscreen frame=1",
        ]
        result = analyze_lines(lines)
        self.assertEqual(result["log"]["ignored_lines"], 4)
        self.assertEqual(result["presents"]["malformed_lines"], 0)
        self.assertEqual(result["telemetry"]["malformed_lines"], 0)

    def test_crlf_line_endings_are_read(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            perf = write_summary(directory, summary_doc())
            log = directory / "stderr.log"
            log.write_bytes(b"HOST_PRESENT_SUBMITTED f=1 buf=0x04000000 fmt=3 stride=512\r\n"
                            b"HOST_PRESENT_SUBMITTED f=2 buf=0x04044000 fmt=3 stride=512\r\n")
            result = perf_attribution.analyze(perf, log)
        self.assertEqual(result["presents"]["well_formed"], 2)
        self.assertEqual(result["presents"]["malformed_lines"], 0)

    def test_overlong_lines_are_bounded_and_classified_by_their_head(self) -> None:
        long_tail = "y" * 5000
        lines = [
            "HOST_PRESENT_SUBMITTED f=1 " + long_tail,
            "unrelated junk " + long_tail,
            present_line(2, BUF_A),
        ]
        result = analyze_lines(lines)
        self.assertEqual(result["log"]["lines"], 3)
        self.assertEqual(result["presents"]["malformed_lines"], 1)
        self.assertEqual(result["log"]["ignored_lines"], 1)
        self.assertEqual(result["presents"]["well_formed"], 1)

    def test_non_utf8_log_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            perf = write_summary(directory, summary_doc())
            log = directory / "stderr.log"
            log.write_bytes(b"\xff\xfe not text\n")
            with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "not valid UTF-8"):
                perf_attribution.analyze(perf, log)

    def test_missing_log_is_refused_with_its_path(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            perf = write_summary(directory, summary_doc())
            with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "cannot read stderr log"):
                perf_attribution.analyze(perf, directory / "absent.log")

    def test_tag_inside_a_line_is_malformed_not_silently_skipped(self) -> None:
        lines = ["PERF_ATTRIB aot_ms=0.000 " + present_line(3, BUF_A), present_line(4, BUF_A)]
        result = analyze_lines(lines)
        self.assertEqual(result["presents"]["malformed_lines"], 1)
        self.assertEqual(result["presents"]["well_formed"], 1)

    def test_every_line_is_counted_in_exactly_one_bucket(self) -> None:
        lines = [
            present_line(1, BUF_A),
            "HOST_PRESENT_SUBMITTED bad",
            perf_line(1000.0, 500.0),
            attrib_line(100.0, 50.0),
            "PERF vblank_total=1 wall_ms=1.000",
            "PERF enabled: 1 Hz aggregate telemetry",
            present_line(2, BUF_B),
        ]
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            log = write_log(directory, lines)
            scan = perf_attribution.scan_log(log)
        self.assertEqual(scan.lines, len(lines))
        self.assertEqual(
            scan.lines,
            scan.presents + scan.malformed_presents + len(scan.perf_rows)
            + len(scan.attrib_rows) + scan.malformed_telemetry + scan.ignored,
        )


class TestVblankIntervals(unittest.TestCase):
    def test_percentiles_and_fps_on_a_known_sequence(self) -> None:
        # Intervals 2, 3, 2, 1, 2: sorted 1, 2, 2, 2, 3.
        result = analyze_lines(alternating_frames([10, 12, 15, 17, 18, 20]))
        stats = result["vblank_intervals"]
        self.assertEqual(stats["intervals"], 5)
        self.assertEqual(stats["median"], 2.0)
        self.assertEqual(stats["p95"], 3.0)
        self.assertEqual(stats["p99"], 3.0)
        self.assertAlmostEqual(stats["mean"], 2.0)
        self.assertAlmostEqual(stats["implied_fps_median"], 59.94 / 2.0)
        self.assertAlmostEqual(stats["implied_fps_mean"], 59.94 / 2.0)

    def test_re_presents_do_not_create_intervals_and_even_median_is_averaged(self) -> None:
        lines = [
            present_line(10, BUF_A),
            present_line(11, BUF_A),
            present_line(12, BUF_B),
            present_line(13, BUF_B),
            present_line(14, BUF_B),
            present_line(15, BUF_A),
        ]
        result = analyze_lines(lines)
        stats = result["vblank_intervals"]
        self.assertEqual(stats["intervals"], 2)
        self.assertEqual(result["presents"]["re_presents"], 3)
        self.assertEqual(stats["median"], 2.5)
        self.assertAlmostEqual(stats["implied_fps_median"], 59.94 / 2.5)

    def test_nearest_rank_percentiles_on_a_hundred_intervals(self) -> None:
        f_values = [0]
        for step in range(1, 101):
            f_values.append(f_values[-1] + step)
        result = analyze_lines(alternating_frames(f_values))
        stats = result["vblank_intervals"]
        self.assertEqual(stats["intervals"], 100)
        self.assertEqual(stats["median"], 50.5)
        self.assertEqual(stats["p95"], 95.0)
        self.assertEqual(stats["p99"], 99.0)
        self.assertAlmostEqual(stats["mean"], 50.5)

    def test_a_single_interval_is_not_a_statistic(self) -> None:
        result = analyze_lines(alternating_frames([5, 8]))
        stats = result["vblank_intervals"]
        self.assertEqual(stats["intervals"], 1)
        self.assertIsNone(stats["median"])
        self.assertIsNone(stats["p95"])
        self.assertIsNone(stats["implied_fps_mean"])
        self.assertIn("need 2 and are n/a", " ".join(result["warnings"]))

    def test_zero_median_gives_no_implied_fps_instead_of_dividing(self) -> None:
        result = analyze_lines(alternating_frames([5, 5, 5]))
        stats = result["vblank_intervals"]
        self.assertEqual(stats["intervals"], 2)
        self.assertEqual(stats["median"], 0.0)
        self.assertIsNone(stats["implied_fps_median"])
        self.assertIsNone(stats["implied_fps_mean"])

    def test_decreasing_f_between_new_frames_is_excluded_and_reported(self) -> None:
        result = analyze_lines(alternating_frames([10, 12, 5, 7]))
        stats = result["vblank_intervals"]
        self.assertEqual(stats["intervals"], 2)
        self.assertEqual(stats["median"], 2.0)
        self.assertEqual(result["presents"]["excluded_intervals"], 1)
        self.assertEqual(result["presents"]["non_monotonic"], 1)
        warnings = " ".join(result["warnings"])
        self.assertIn("below the previous present", warnings)
        self.assertIn("interval(s) excluded", warnings)

    def test_decreasing_f_on_a_re_present_is_reported(self) -> None:
        lines = [present_line(10, BUF_A), present_line(9, BUF_A), present_line(11, BUF_B)]
        result = analyze_lines(lines)
        self.assertEqual(result["presents"]["non_monotonic"], 1)
        self.assertEqual(result["presents"]["excluded_intervals"], 0)
        self.assertEqual(result["vblank_intervals"]["intervals"], 1)

    def test_equal_f_is_not_a_monotonic_violation(self) -> None:
        result = analyze_lines([present_line(10, BUF_A), present_line(10, BUF_B)])
        self.assertEqual(result["presents"]["non_monotonic"], 0)
        # One zero-length interval is recorded, but a single interval is not a statistic.
        self.assertEqual(result["vblank_intervals"]["intervals"], 1)
        self.assertIsNone(result["vblank_intervals"]["median"])


class TestCostShares(unittest.TestCase):
    def test_shares_come_from_paired_one_second_lines(self) -> None:
        lines = [
            perf_line(1000.0, 600.0), attrib_line(400.0, 100.0),
            perf_line(1000.0, 300.0), attrib_line(200.0, 50.0),
        ]
        result = analyze_lines(lines)
        cost = result["cost_share"]
        self.assertEqual(result["telemetry"]["intervals"], 2)
        self.assertAlmostEqual(result["telemetry"]["wall_ms"], 2000.0)
        self.assertAlmostEqual(cost["cpu"]["ms"], 900.0)
        self.assertAlmostEqual(cost["cpu"]["share"], 0.45)
        self.assertAlmostEqual(cost["aot"]["share"], 0.30)
        self.assertAlmostEqual(cost["ge_cpu"]["share"], 0.075)

    def test_unpaired_telemetry_is_reported_and_left_out(self) -> None:
        lines = [
            perf_line(1000.0, 500.0), attrib_line(100.0, 10.0),
            perf_line(1000.0, 500.0), attrib_line(100.0, 10.0),
            perf_line(1000.0, 999.0),
        ]
        result = analyze_lines(lines)
        self.assertEqual(result["telemetry"]["intervals"], 2)
        self.assertEqual(result["telemetry"]["unpaired_lines"], 1)
        self.assertAlmostEqual(result["telemetry"]["wall_ms"], 2000.0)
        self.assertAlmostEqual(result["cost_share"]["cpu"]["share"], 0.5)
        self.assertIn("unpaired PERF or PERF_ATTRIB", " ".join(result["warnings"]))

    def test_malformed_telemetry_line_is_counted_and_not_used(self) -> None:
        lines = [
            perf_line(1000.0, 500.0), attrib_line(100.0, 10.0),
            "PERF vblank_total=1 wall_ms=1000.000 fps=59.940",
        ]
        result = analyze_lines(lines)
        self.assertEqual(result["telemetry"]["malformed_lines"], 1)
        self.assertEqual(result["telemetry"]["intervals"], 1)
        self.assertIn("malformed PERF or PERF_ATTRIB", " ".join(result["warnings"]))

    def test_other_perf_lines_are_ignored_not_malformed(self) -> None:
        lines = [
            "PERF enabled: 1 Hz aggregate telemetry",
            "PERF_ATTRIB vblank_owed owed=1 coalesced=0 delivered=1",
            perf_line(1000.0, 500.0), attrib_line(100.0, 10.0),
        ]
        result = analyze_lines(lines)
        self.assertEqual(result["telemetry"]["malformed_lines"], 0)
        self.assertEqual(result["log"]["ignored_lines"], 2)
        self.assertEqual(result["telemetry"]["intervals"], 1)

    def test_no_telemetry_gives_no_shares_and_says_how_to_get_them(self) -> None:
        result = analyze_lines([present_line(1, BUF_A)])
        self.assertIsNone(result["cost_share"]["cpu"]["ms"])
        self.assertIsNone(result["cost_share"]["cpu"]["share"])
        self.assertIsNone(result["telemetry"]["wall_ms"])
        self.assertIn("SR_PERF=1", " ".join(result["warnings"]))


class TestSummary(unittest.TestCase):
    def test_whole_run_shares_come_from_the_summary(self) -> None:
        result = analyze_lines([present_line(1, BUF_A)], summary_doc())
        summary = result["summary"]
        self.assertAlmostEqual(summary["wall_ms"], 10_000.0)
        self.assertEqual(summary["vblanks"], 600)
        self.assertEqual(summary["presents"], 60)
        self.assertAlmostEqual(summary["guest_share"], 0.6)
        self.assertAlmostEqual(summary["aot_share"], 0.3)
        self.assertAlmostEqual(summary["ge_cpu_share"], 0.1)

    def test_zero_wall_time_gives_no_whole_run_shares(self) -> None:
        result = analyze_lines([], summary_doc(wall_ns=0, guest_ns=0, aot_ns=0, ge_cpu_ns=0))
        self.assertIsNone(result["summary"]["guest_share"])
        self.assertIsNone(result["summary"]["aot_share"])

    def test_wrong_schema_is_refused(self) -> None:
        doc = summary_doc()
        doc["schema"] = "nakagawa-perf-v0"
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            perf = write_summary(directory, doc)
            log = write_log(directory, [])
            with self.assertRaisesRegex(perf_attribution.PerfSummaryError, "nakagawa-perf-v1"):
                perf_attribution.analyze(perf, log)

    def test_missing_vblank_presents_is_refused_not_defaulted(self) -> None:
        doc = summary_doc()
        del doc["vblanks"]["presents"]
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            perf = write_summary(directory, doc)
            log = write_log(directory, [])
            with self.assertRaisesRegex(perf_attribution.PerfAttributionError, r"vblanks\.presents"):
                perf_attribution.analyze(perf, log)

    def test_negative_or_boolean_counter_is_refused(self) -> None:
        for bad in (-1, True):
            with self.subTest(value=bad):
                doc = summary_doc(presents=60)
                doc["vblanks"]["presents"] = bad
                with tempfile.TemporaryDirectory() as scratch:
                    directory = Path(scratch)
                    perf = write_summary(directory, doc)
                    log = write_log(directory, [])
                    with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "non-negative"):
                        perf_attribution.analyze(perf, log)


class TestSourcePins(unittest.TestCase):
    """The formats the parser reads are the formats the runtime prints, rendered from its source."""

    def test_host_present_line_parses_as_hle_c_prints_it(self) -> None:
        source = hle_sources.text()
        literal = c_literal_run(source, '"HOST_PRESENT_SUBMITTED f=')
        self.assertEqual(literal, "HOST_PRESENT_SUBMITTED f=%u buf=0x%08x fmt=%d stride=%d\\n")
        rendered = render_c_format(literal)
        self.assertIsNotNone(perf_attribution.PRESENT_PATTERN.fullmatch(rendered), rendered)

    def test_perf_line_parses_as_perf_c_prints_it(self) -> None:
        source = (ROOT / "src" / "rt" / "perf.c").read_text(encoding="utf-8")
        literal = c_literal_run(source, '"PERF vblank_total=')
        rendered = render_c_format(literal)
        self.assertIsNotNone(perf_attribution.PERF_PATTERN.fullmatch(rendered), rendered)
        keys = re.findall(r"([a-z0-9_]+)=", literal.replace("\\n", ""))
        self.assertEqual(keys, [key for key, _ in perf_attribution.PERF_FIELDS])

    def test_perf_attrib_line_parses_as_perf_c_prints_it(self) -> None:
        source = (ROOT / "src" / "rt" / "perf.c").read_text(encoding="utf-8")
        literal = c_literal_run(source, '"PERF_ATTRIB aot_ms=')
        rendered = render_c_format(literal)
        self.assertIsNotNone(perf_attribution.ATTRIB_PATTERN.fullmatch(rendered), rendered)
        keys = re.findall(r"([a-z0-9_]+)=", literal.replace("\\n", ""))
        self.assertEqual(keys, [key for key, _ in perf_attribution.ATTRIB_FIELDS])

    def test_summary_schema_is_the_one_perf_c_writes(self) -> None:
        source = (ROOT / "src" / "rt" / "perf.c").read_text(encoding="utf-8")
        self.assertIn(r'\"schema\":\"nakagawa-perf-v1\"', source)

    def test_display_period_in_microseconds_has_one_definition(self) -> None:
        """The scheduler, perf, videorec and audio code share one 16683 us display period (#2361)."""
        period = re.compile(r"\b16683[uUlL]*\b")
        rt = ROOT / "src" / "rt"
        hits = [f"{path.name}:{number}: {line.strip()}"
                for path in sorted([*rt.glob("*.c"), *rt.glob("*.h")])
                for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1)
                if period.search(line)]
        self.assertEqual(len(hits), 1, "\n".join(hits))
        self.assertRegex(hits[0], r"^perf\.h:\d+: #define SR_DISPLAY_PERIOD_US 16683u\b")


class _BenchmarkFixture(unittest.TestCase):
    def setUp(self) -> None:
        tree = tempfile.TemporaryDirectory()
        self.addCleanup(tree.cleanup)
        self.root = Path(tree.name)
        self.runtime = self.root / "runtime-first.exe"
        self.runtime.write_bytes(b"synthetic runtime")
        self.runtime_sha = hashlib.sha256(b"synthetic runtime").hexdigest()
        self.route = self.root / "planned.route"
        self.route.write_bytes(b"synthetic route input")
        self.route_sha = hashlib.sha256(b"synthetic route input").hexdigest()
        self.launcher: Path | None = None
        self.document = summary_doc()
        self.document["benchmark"] = {"run_id": "test-1", "origin_ns": 1000000, "planned": 2,
                                      "completed": 2, "mode": "ge.vertex_cache", "valid": True,
                                      "runtime_sha256": self.runtime_sha, "runtime_pid": 51,
                                      "route_sha256": self.route_sha}
        self.evidence: dict[str, Any] = {
            "run_id": "test-1", "operator_source_commit": "a" * 40,
            "windows": [[2, 5], [7, 9]], "exit_code": 0, "timed_out": False,
            "launch": {"mode": "direct", "runtime_pid": 51},
            "cpu": "Synthetic CPU", "gpu": "Synthetic GPU", "os": "Synthetic OS",
            "renderer": "software", "vsync": "fifo", "cache_state": "warm",
            "host_observation": {
                "state": "idle", "basis": "Observed no concurrent jobs throughout the route",
                "begin_wall_ns": 0, "end_wall_ns": 7000000,
            },
        }
        self.lines = [
            "PERF_BENCH_BEGIN run_id=test-1 origin_ns=1000000 planned=2 mode=ge.vertex_cache"
            f" runtime_sha256={self.runtime_sha} runtime_pid=51 route_sha256={self.route_sha}",
            self.edge(1, "begin", 2, 1000000, 8, 20000, 0),
            self.edge(1, "end", 5, 3000000, 9, 23000, 1),
            "PERF_AB id=1 path=ge.vertex_cache arm=A eligible=2 hits=0",
            self.edge(2, "begin", 7, 4000000, 10, 24000, 1),
            self.edge(2, "end", 9, 5000000, 11, 25000, 1),
            "PERF_AB id=2 path=ge.vertex_cache arm=B eligible=2 hits=1",
            "PERF_BENCH_END run_id=test-1 completed=2",
            "ROUTE_OK: 9 steps completed by vblank 11",
        ]

    @staticmethod
    def edge(ordinal: int, edge: str, step: int, wall: int, vblank: int, guest: int, reads: int) -> str:
        return (f"PERF_LOAD id={ordinal} edge={edge} step={step} wall_ns={wall} vblank={vblank} "
                f"guest_us={guest} paced=1 clock_epoch=0 iso_reads={reads} iso_bytes={4096 * reads} "
                f"iso_ns={700 * reads} vfs_reads=0 vfs_ns=0 umd_us={900 * reads} "
                "present_submits=0 idle_ns=0 audio_frames=0")

    def analyze(self, strict: bool = True) -> dict[str, Any]:
        perf = write_summary(self.root, self.document)
        log = write_log(self.root, self.lines)
        evidence = self.root / "evidence.json"
        evidence.write_text(json.dumps(self.evidence), encoding="utf-8")
        result = perf_attribution.analyze(
            perf, log, evidence if strict else None,
            runtime=self.runtime if strict else None,
            route=self.route if strict else None, launcher=self.launcher,
        )
        return cast("dict[str, Any]", result)


class TestBenchmarkWindows(_BenchmarkFixture):
    def test_valid_paired_windows_have_load_columns_even_without_frames(self) -> None:
        report = self.analyze()
        bench = report["benchmark"]
        self.assertEqual(bench["guard"], "PASS")
        a, b = bench["windows"]
        self.assertEqual(a["wall_ns"], 2000000)
        self.assertEqual(a["guest_us"], 3000)
        self.assertEqual(a["iso_reads"], 1)
        self.assertEqual(a["iso_bytes"], 4096)
        self.assertEqual(a["umd_us"], 900)
        self.assertEqual(a["present_submits"], 0)
        self.assertEqual((a["arm"]["hits"], b["arm"]["hits"]), (0, 1))
        self.assertIn("Measured route windows", perf_attribution.render_markdown(report))

    def test_refuses_an_unfinished_or_duplicate_window_without_breaking_diagnostics(self) -> None:
        self.lines.pop(2)
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "missing, duplicate or crossed"):
            self.analyze()
        report = self.analyze(strict=False)
        self.assertNotIn("benchmark", report)
        self.assertTrue(any(warning.startswith("benchmark refused") for warning in report["warnings"]))

    def test_refuses_a_summary_from_another_run(self) -> None:
        self.document["benchmark"]["run_id"] = "unrelated"
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "identifiers disagree"):
            self.analyze()

    def test_refuses_a_candidate_with_only_one_executable_byte_changed(self) -> None:
        self.assertEqual(self.analyze()["benchmark"]["guard"], "PASS")
        self.runtime.write_bytes(b"synthetic runtimE")
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "runtime executable"):
            self.analyze()

    def test_refuses_one_changed_route_byte_and_labels_operator_revision(self) -> None:
        report = self.analyze()["benchmark"]
        self.assertEqual(report["operator_source_commit"], "a" * 40)
        self.assertEqual(report["route_sha256"], self.route_sha)
        self.route.write_bytes(b"synthetic route inpuT")
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "route bytes"):
            self.analyze()

    def test_refuses_runtime_image_in_parent_role(self) -> None:
        self.launcher = self.runtime
        self.evidence["launch"] = {
            "mode": "launcher", "runtime_pid": 51, "observed_parent_pid": 50,
            "observed_parent_sha256": self.runtime_sha,
        }
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "expected parent"):
            self.analyze()

    def test_requires_observed_parent_for_launcher_run(self) -> None:
        self.launcher = self.root / "launcher.exe"
        self.launcher.write_bytes(b"synthetic launcher")
        self.evidence["launch"] = {
            "mode": "launcher", "runtime_pid": 51, "observed_parent_pid": 50,
            "observed_parent_sha256": hashlib.sha256(b"synthetic launcher").hexdigest(),
        }
        self.assertEqual(self.analyze()["benchmark"]["guard"], "PASS")
        self.evidence["launch"]["runtime_pid"] = 52
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "runtime process"):
            self.analyze()
        self.evidence["launch"]["runtime_pid"] = 51
        self.launcher.write_bytes(b"synthetic launchEr")
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "expected parent"):
            self.analyze()

    def test_refuses_a_route_failure_even_with_good_measurement_rows(self) -> None:
        self.lines.append("ROUTE_FAIL: synthetic stop after an apparent success")
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "successful route completion"):
            self.analyze()

    def test_refuses_a_clock_change_during_the_window(self) -> None:
        self.lines[2] = self.lines[2].replace("clock_epoch=0", "clock_epoch=2")
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "clock mode change"):
            self.analyze()

    @staticmethod
    def pause_log() -> list[str]:
        return ["SR_PAUSE: entered vcount=8 vtime_us=21200",
                "SR_PAUSE: resumed vcount=8 vtime_us=21200 paused_ms=1"]

    def test_refuses_pause_in_a_window_but_accepts_a_pause_between_arms(self) -> None:
        self.lines[2:2] = self.pause_log()
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "overlapped a runtime pause"):
            self.analyze()
        del self.lines[2:4]
        self.lines[4:4] = self.pause_log()
        self.assertEqual(self.analyze()["benchmark"]["guard"], "PASS")

    def test_automatic_load_requires_observed_balanced_runtime_transitions(self) -> None:
        self.evidence["load_treatment"] = "automatic"
        self.evidence["windows"] = [[2, 5]]
        self.document["benchmark"].update(mode="load", planned=1, completed=1)
        self.lines = [
            self.lines[0].replace("mode=ge.vertex_cache", "mode=load").replace("planned=2", "planned=1"),
            self.lines[1], "AUTO_LOAD: on", "AUTO_LOAD: off", self.lines[2].replace("clock_epoch=0", "clock_epoch=1"),
            self.lines[7].replace("completed=2", "completed=1"), self.lines[8],
        ]
        self.assertEqual(self.analyze()["benchmark"]["windows"][0]["automatic_loads"], 1)
        self.lines[3:3] = self.pause_log()
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "overlapped a runtime pause"):
            self.analyze()
        del self.lines[3:5]
        self.lines[2:4] = ["FAST_FORWARD: on", "FAST_FORWARD: off"]
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "complete observed Automatic"):
            self.analyze()
        self.lines[2:4] = ["AUTO_LOAD: on", "AUTO_LOAD: on"]
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "complete observed Automatic"):
            self.analyze()

    def test_refuses_busy_and_missing_host_observation(self) -> None:
        for role in ("busy", "unknown"):
            with self.subTest(role=role):
                self.evidence["host_observation"]["state"] = role
                with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "quiet-host"):
                    self.analyze()

    def test_refuses_a_window_outside_the_observed_host_interval(self) -> None:
        self.evidence["host_observation"]["end_wall_ns"] = 3500000
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "cover all measured"):
            self.analyze()

    def test_refuses_a_recorded_route_plan_that_does_not_match(self) -> None:
        self.evidence["windows"][1] = [7, 10]
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "route windows differ"):
            self.analyze()

    def test_refuses_missing_or_unequal_work_and_wrong_renderer(self) -> None:
        expected = self.lines[6]
        for alteration in ("eligible=0 hits=0", "eligible=3 hits=1", "eligible=2 hits=0"):
            self.lines[6] = expected.replace("eligible=2 hits=1", alteration)
            with self.subTest(alteration=alteration), self.assertRaisesRegex(
                    perf_attribution.PerfAttributionError, "unequal or inactive"):
                self.analyze()
        self.lines[6] = expected
        self.evidence["renderer"] = "vulkan"
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "requires the software GE"):
            self.analyze()

    def test_refuses_incomplete_exit_metadata(self) -> None:
        self.evidence["timed_out"] = True
        with self.assertRaisesRegex(perf_attribution.PerfAttributionError, "timed out"):
            self.analyze()

    def test_strict_cli_rejects_invalid_benchmark_without_printing_result(self) -> None:
        self.lines.pop()
        perf = write_summary(self.root, self.document)
        log = write_log(self.root, self.lines)
        evidence = self.root / "evidence.json"
        evidence.write_text(json.dumps(self.evidence), encoding="utf-8")
        run = subprocess.run(
            [sys.executable, str(ROOT / "tools/perf_attribution.py"), "--perf", str(perf),
             "--stderr", str(log), "--benchmark-evidence", str(evidence), "--benchmark-runtime", str(self.runtime),
             "--benchmark-route", str(self.route)],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(run.returncode, 2, run.stderr)
        self.assertFalse(run.stdout)
        self.assertIn("successful route completion", run.stderr)


class _FlipFixture(_BenchmarkFixture):
    def setUp(self) -> None:
        super().setUp()
        self.document["benchmark"].update(mode="load", planned=1, completed=1)
        self.evidence["windows"] = [[2, 5]]
        self.evidence["host_observation"]["end_wall_ns"] = 2_000_000_000
        self.lines = [
            self.lines[0].replace("planned=2 mode=ge.vertex_cache", "planned=1 mode=load"),
            present_line(8, BUF_A),
            self.edge(1, "begin", 2, 100_000_000, 8, 20000, 0),
            present_line(8, BUF_A), present_line(8, BUF_B),
            present_line(9, BUF_B), present_line(10, BUF_A), present_line(12, BUF_B),
            self.edge(1, "end", 5, 200_000_000, 12, 23000, 0),
            present_line(12, BUF_A),
            "PERF_BENCH_END run_id=test-1 completed=1",
            "ROUTE_OK: 5 steps completed by vblank 12",
        ]
        source = (ROOT / "src/rt/perf.c").read_text(encoding="utf-8")
        self.header = c_literal_run(source, '"vcount,vblanks,').removesuffix("\\n")
        self.gpu = c_literal_run(source, '",gpu_ms,gpu_render_ms,').removesuffix("\\n")
        self.frames = self.root / "frames.csv"
        self.set_frames([(8, 0, "20.000"), (9, 1, "10.000"), (10, 1, "20.001"),
                         (12, 2, "40.000"), (12, 0, "50.000")])

    def set_frames(self, rows: list[tuple[int, int, str]], *, gpu: bool = False) -> None:
        # The first present starts the clock. Only subsequent new frames have a row.
        lines = [self.header + (self.gpu if gpu else "")]
        bins = [0] * 5
        for f, step, wall in rows:
            bins[min(step, 4)] += 1
            tail = ["0.000" if name.endswith("_ms") else "0" for name in self.header.split(",")[4:]]
            lines.append(f"{f},{step},,{wall}," + ",".join(tail) + ("," * 7 if gpu else ""))
        self.frames.write_text("\n".join(lines) + "\n", encoding="utf-8")
        self.document["frames"] = {"new": len(rows) + 1, "intervals": len(rows),
                                   "interval_vblanks": sum(row[1] for row in rows),
                                   "work": {"frames": 0, "ns": 0, "max_ns": 0},
                                   "intervals_by_vblanks": bins}

    def args(self) -> list[str]:
        log = write_log(self.root, self.lines)
        self.evidence.update(present_trace_sha256=hashlib.sha256(log.read_bytes()).hexdigest(),
                             perf_frames_sha256=hashlib.sha256(self.frames.read_bytes()).hexdigest())
        return ["--perf", str(write_summary(self.root, self.document)),
                "--stderr", str(log),
                "--benchmark-evidence", str(write_summary(self.root, self.evidence, "evidence.json")),
                "--benchmark-runtime", str(self.runtime), "--benchmark-route", str(self.route),
                "--flip-baseline", str(self.frames)]

    def baseline(self) -> list[dict[str, Any]]:
        run = run_cli(*self.args(), "--format", "json")
        self.assertEqual(run.returncode, 0, run.stderr)
        return cast("list[dict[str, Any]]", json.loads(run.stdout)["flip_baseline"])

    def refused(self, reason: str) -> None:
        run = run_cli(*self.args())
        self.assertEqual(run.returncode, 2)
        self.assertEqual(run.stdout, "")
        self.assertIn(reason, run.stderr)


class TestFlipBaseline(_FlipFixture):
    def test_log_order_at_edges_and_same_address_redraw(self) -> None:
        # The first in-window present repeats the pre-window address. The redraw
        # at 9 contributes 10 ms to the next flip, but does not add a flip.
        self.assertEqual(self.baseline(), [{"id": 1, "flips": 3, "fps": 30.0, "intervals": 2,
                                            "median_ms": 35.0005, "p95_ms": 40.0}])
        self.assertIn("Guarded framebuffer flips", run_cli(*self.args()).stdout)
        self.assertNotIn("flip_baseline", self.analyze())
        self.assertIsNone(perf_attribution.scan_log(write_log(self.root, self.lines)).trace)

    def test_two_windows_do_not_share_an_interval(self) -> None:
        self.evidence["windows"].append([7, 9])
        self.document["benchmark"].update(planned=2, completed=2)
        self.lines = [self.lines[0].replace("planned=1", "planned=2"),
                      self.edge(1, "begin", 2, 0, 0, 0, 0), *alternating_frames([1, 2]),
                      self.edge(1, "end", 5, 100_000_000, 2, 20000, 0),
                      self.edge(2, "begin", 7, 300_000_000, 3, 30000, 0), *alternating_frames([3, 4]),
                      self.edge(2, "end", 9, 500_000_000, 4, 40000, 0),
                      "PERF_BENCH_END run_id=test-1 completed=2", "ROUTE_OK: 9 steps completed by vblank 4"]
        self.set_frames([(2, 1, "10.000"), (3, 1, "220.000"), (4, 1, "40.000")])
        self.assertEqual([(row["fps"], row["median_ms"]) for row in self.baseline()], [(20, 10), (10, 40)])
        # Even allowing for rounding, the third frame must precede its begin edge.
        self.set_frames([(2, 1, "10.000"), (3, 1, "199.999"), (4, 1, "40.000")])
        self.refused("wall times")

    def test_first_present_starts_clock_and_nearest_rank(self) -> None:
        for count, p95 in ((1, 1), (19, 19), (20, 19), (21, 20)):
            with self.subTest(count=count):
                self.lines[1:-2] = [self.edge(1, "begin", 2, 0, 0, 0, 0),
                                    *alternating_frames(list(range(1, count + 2))),
                                    self.edge(1, "end", 5, 1_000_000_000, count + 1, 23000, 0)]
                self.lines[-1] = f"ROUTE_OK: 5 steps completed by vblank {count + 1}"
                self.set_frames([(i + 1, 1, f"{i}.000") for i in range(1, count + 1)], gpu=True)
                row, = self.baseline()
                self.assertEqual((row["fps"], row["median_ms"], row["p95_ms"]),
                                 (count + 1, (count + 1) / 2, p95))

    def test_requires_evidence_and_respects_refused_guard(self) -> None:
        args = self.args()
        run = run_cli(*args[:4], *args[-2:])
        self.assertEqual(run.returncode, 2)
        self.assertIn("--benchmark-evidence", run.stderr)
        self.evidence["host_observation"]["state"] = "busy"
        self.refused("busy host")

    def test_missing_redraw_or_first_present(self) -> None:
        original = self.lines
        for missing in ((5,), (1, 3), (6,), (9,)):
            with self.subTest(missing=missing):
                self.lines = [line for i, line in enumerate(original) if i not in missing]
                self.refused("present")

    def test_first_observed_present_on_begin_vblank_could_be_a_repeat(self) -> None:
        self.lines.pop(1)
        self.refused("ambiguous first present")

    def test_post_capture_edits_are_refused_even_when_the_counters_still_match(self) -> None:
        for index in (3, -1):
            with self.subTest(index=index):
                args = self.args()
                path = Path(args[index])
                data = path.read_bytes()
                path.write_bytes(data.replace(b"20.001", b"20.002") if index == -1 else data + b"\n")
                run = run_cli(*args)
                self.assertEqual(run.returncode, 2)
                self.assertEqual(run.stdout, "")
                self.assertIn("capture", run.stderr)
                path.write_bytes(data)

    def test_frame_work_counts_and_rounded_times(self) -> None:
        csv = self.frames.read_text(encoding="utf-8").replace("8,0,,", "8,0,1.000,")
        self.frames.write_text(csv, encoding="utf-8")
        work = self.document["frames"]["work"]
        work.update(frames=1, ns=1_000_490, max_ns=1_000_490)
        self.assertEqual(self.baseline()[0]["flips"], 3)
        for key, bad in (("frames", 2), ("ns", 1_000_501), ("max_ns", 1_000_501)):
            with self.subTest(key=key):
                old = work[key]
                work[key] = bad
                self.refused("work")
                work[key] = old

    def test_work_total_and_maximum_must_fit_the_same_samples(self) -> None:
        csv = self.frames.read_text(encoding="utf-8").replace("8,0,,", "8,0,1.000,").replace("9,1,,", "9,1,2.000,")
        self.frames.write_text(csv, encoding="utf-8")
        work = self.document["frames"]["work"]
        work.update(frames=2, ns=3_000_000, max_ns=1_999_510)
        self.assertEqual(self.baseline()[0]["flips"], 3)
        # Each summary value fits its own rounding budget. Together they force
        # 1,001,470 ns for the smaller sample, which would print as 1.001.
        work["ns"] = 3_000_980
        self.refused("work")
        work.update(ns=3_000_000, max_ns=2_000_501)
        self.refused("work")

    def test_csv_counter_overflow(self) -> None:
        lines = self.frames.read_text(encoding="utf-8").splitlines()
        row = lines[1].split(",")
        row[lines[0].split(",").index("ge_cpu_calls")] = str(1 << 64)
        lines[1] = ",".join(row)
        self.frames.write_text("\n".join(lines) + "\n", encoding="utf-8")
        self.refused("ge_cpu_calls")

    def test_automatic_loading_is_not_a_normally_paced_baseline(self) -> None:
        self.evidence["load_treatment"] = "automatic"
        self.lines[8] = self.lines[8].replace("clock_epoch=0", "clock_epoch=1")
        self.lines[3:3] = ["AUTO_LOAD: on", "AUTO_LOAD: off"]
        self.assertEqual(self.analyze()["benchmark"]["guard"], "PASS")
        self.refused("normal pacing")

    def test_ambiguous_redraw_and_disordered_edge(self) -> None:
        self.lines.insert(6, present_line(9, BUF_B))
        self.refused("ambiguous")
        self.lines.pop(6)
        self.lines[2] = self.lines[2].replace("vblank=8", "vblank=9")
        self.refused("VBlank")

    def test_frame_counts_and_histogram_must_reconcile(self) -> None:
        for key, wrong in (("new", 5), ("intervals", 4), ("interval_vblanks", 5),
                           ("intervals_by_vblanks", [2, 1, 2, 0, 0])):
            with self.subTest(key=key):
                original = self.document["frames"][key]
                self.document["frames"][key] = wrong
                self.refused("frames")
                self.document["frames"][key] = original

    def test_csv_truncation_discontinuity_and_impossible_wall_times(self) -> None:
        csv = self.frames.read_text(encoding="utf-8")
        for broken in (csv.rsplit("\n", 2)[0], csv.replace("9,1,,", "9,2,,").replace("12,2,,", "12,1,,"),
                       csv.replace("20.001", "200.001"), csv.replace("20.001", "0.000"),
                       csv.replace("10,1,,", "10,1,"), csv.replace("wall_ms", "wall_sec")):
            with self.subTest(broken=broken):
                self.frames.write_text(broken, encoding="utf-8")
                self.refused("SR_PERF_FRAMES")

    def test_no_complete_interval_is_a_baseline_refusal_only(self) -> None:
        self.lines[3:8] = [present_line(9, BUF_B)]
        self.set_frames([(9, 1, "50.000"), (12, 3, "100.000")])
        self.assertEqual(self.analyze()["benchmark"]["guard"], "PASS")
        self.refused("no complete interval")


class _PackageFixture(_FlipFixture):
    """The one-command job, with a fake runtime that writes the synthetic capture of _FlipFixture.

    Each run's known answer: 3 flips in 100 ms is 30 FPS, a repeated address adds none, and the
    intervals 30.001 and 40.000 ms give a 35.0005 ms median and a 40 ms p95.
    """

    COMMIT = "c" * 40
    FATAL = ("CHEATS_ON", "WRONG_MODE", "RENDER_FALLBACK", "WRONG_ROUTE", "SETTINGS_UNKNOWN")

    def setUp(self) -> None:
        super().setUp()
        self.good_lines = ["sdl3vk: using GPU Y",
                           "sdl3vk: swapchain created: present mode FIFO (VSync on); surface offers FIFO MAILBOX",
                           "sdl3vk: init ok (1920x1088 swapchain, fmt 44, gamepad=none)",
                           "gegpu: render scale 2x (960x544 internal)",
                           "BOOT_EVENT phase=render_path presenter=vulkan ge=gpu fallback=none t_ns=5",
                           "gegpu: pipeline cache: loaded 4096 bytes (gpu.bin)", *self.lines,
                           "BOOT_EVENT phase=exit_at_vblank vblanks=900 (SR_EXIT_AT_VBLANK=900)"]
        self.package = self.root / "package"
        self.package.mkdir()
        (self.package / "game.exe").write_bytes(b"synthetic runtime")
        (self.package / "game_image.bin").write_bytes(b"synthetic image")
        self.facts = {"cpu": "CPU X", "os": "Windows 11 build 1.2", "driver": "31.0", "display": "2560x1440 at 120 Hz"}
        self.recorded = {"game.exe": self.runtime_sha}
        self.record: dict[str, Any] = {
            "title": {"display_name": "Synthetic Tennis"},
            "title_input_identity": {"disc": {"id": "TEST00001", "region": "NA", "disc_version": "1.01"}},
            "executable": {"path": "game.exe", "sha256": self.runtime_sha},
            "runtime": {"source_commit": {"commit": self.COMMIT, "origin": "install-record", "reason": None}},
        }
        seed = self.root / "seed"
        (seed / "memstick").mkdir(parents=True)
        (seed / "memstick" / "save").write_text("start", encoding="utf-8")
        self.arm: dict[str, Any] = {
            "game": "Synthetic Tennis", "disc": "TEST-00001 1.01", "mode": "Authentic", "route": "three points",
            "package": "package", "pad": "planned.route", "arguments": ["--root", "{run}/memstick", "{package}"],
            "window": [2, 5], "exit_at_vblank": 900, "env": {"SR_WINDOW_HIDDEN": "1", "SR_MEMSTICK": "{run}/memstick",
                                                             "SR_BOOT_PATH": "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN"},
            "timeout_seconds": 60, "seed": "seed",
        }
        self.plan: dict[str, Any] = {
            "release": "v0.1.0", "runs": 1, "arms": [self.arm]}
        self.out = self.root / "captures"
        self.launches: list[tuple[list[str], dict[str, str]]] = []
        # One entry per launch: the changes to that run. The first launch is the unmeasured warm-up.
        self.script: list[dict[str, Any]] = []
        self.caches: list[str] = []  # What each launch found in its pipeline cache.

    def fake_run(self, command: list[str], package: Path, env: dict[str, str], timeout: int,
                 cwd: Path) -> dict[str, Any]:
        self.launches.append((command, env))
        self.assertEqual(package, self.package.resolve())
        # Like the real one, it saves on its Memory Stick, in its registry and in its pipeline cache.
        self.assertEqual({path.name for path in Path(env["SR_MEMSTICK"]).iterdir()},
                         {path.name for path in (self.root / "seed" / "memstick").iterdir()})
        self.assertFalse(Path(env["SR_SYSTEM_REGISTRY"]).exists() or Path(env["SR_FSDIR"]).exists())
        self.assertEqual([path.name for path in Path(env["SR_USER_DATA_ROOT"]).iterdir()], ["cache"])
        (Path(env["SR_MEMSTICK"]) / "new-save").write_text("x", encoding="utf-8")
        Path(env["SR_SYSTEM_REGISTRY"]).parent.mkdir()
        Path(env["SR_SYSTEM_REGISTRY"]).write_text("{}", encoding="utf-8")
        pipelines = Path(env["SR_USER_DATA_ROOT"]) / "cache" / "gegpu" / "gpu.bin"
        self.caches.append(pipelines.read_text(encoding="utf-8") if pipelines.exists() else "")
        pipelines.write_text(f"run {len(self.launches)}", encoding="utf-8")
        # Every run starts from the seed, not from what the last one left.
        self.assertEqual((cwd / "memstick" / "save").read_text(encoding="utf-8"), "start")
        (cwd / "memstick" / "save").write_text("played", encoding="utf-8")
        change = self.script[len(self.launches) - 1] if len(self.launches) <= len(self.script) else {}
        run_id = env["SR_PERF_RUN_ID"]
        lines = [line.replace("run_id=test-1", f"run_id={run_id}") for line in change.get("lines", self.good_lines)]
        (cwd / "stderr.log").write_text("".join(f"{line}\n" for line in lines), encoding="utf-8")
        self.document["benchmark"]["run_id"] = run_id
        (cwd / "perf.json").write_text(json.dumps(self.document), encoding="utf-8")
        csv = change.get("csv", self.frames.read_text(encoding="utf-8"))
        (cwd / "frames.csv").write_text(csv, encoding="utf-8")
        return {"pid": change.get("pid", 51), "exit_code": change.get("exit_code", 0),
                "timed_out": change.get("timed_out", False), "elapsed_ns": 10_000_000_000,
                "samples": change.get("samples", [(0, 5_000_000_000, 1.25), (5_000_000_000, 10_000_000_000, 0.5)])}

    def write_plan(self, data: dict[str, Any]) -> Path:
        (self.package / "package.json").write_text(json.dumps(self.record), encoding="utf-8")
        self.recorded.setdefault("game_image.bin", hashlib.sha256(b"synthetic image").hexdigest())
        self.recorded["package.json"] = hashlib.sha256((self.package / "package.json").read_bytes()).hexdigest()
        (self.package / "completion-manifest.json").write_text(json.dumps(
            {"artifacts": [{"path": path, "sha256": digest} for path, digest in self.recorded.items() if digest]}),
            encoding="utf-8")
        plan = self.root / "plan.json"
        plan.write_text(json.dumps(data), encoding="utf-8")
        return plan

    def job(self, *, check: bool = False) -> tuple[int, str, str]:
        args = ["--release-baseline", str(self.write_plan(self.plan)), "--candidate", self.COMMIT]
        out, err = io.StringIO(), io.StringIO()
        with (mock.patch.object(perf_attribution, "_run_measured", self.fake_run),
              mock.patch.object(perf_attribution, "_host_facts", lambda gpu: {**self.facts}),
              contextlib.redirect_stdout(out), contextlib.redirect_stderr(err)):
            status = perf_attribution.main(args if check else [*args, "--baseline-out", str(self.out)])
        return status, out.getvalue(), err.getvalue()


class TestAceComparison(_PackageFixture):
    """Synthetic title. Sources: perf.c sr_perf_present_frame, hle_route.c, audio_sdl3.c and ace.c."""

    LINE = ("v1;tier=ace;af=0;text=off;readout=off;notice=off;wide=fill;smooth=off;"
            "sas=off;tess=off;twin=off;wideshape=21:9;cull=on")
    AUDIO = ("AUDIOSTAT_HOST: state=active driver=test pushed=100 underruns=0 overruns=0 "
             "backpressure=0 peak_q=1 queued=1 lead_ms=0")
    SAMPLES = "vblank,clock,points\n8,0,0\n9,1,0\n10,2,1\n11,3,1\n12,4,2\n"

    def setUp(self) -> None:
        super().setUp()
        self.arm.update(mode="Ace", timing_package="pkg.60", ace=self.LINE)
        self.record["cache"] = {"codegen_options": {"enhancement_package_id": "pkg.60",
                                                    "enhancement_package_sha256": "a" * 64}}
        self.plan = {"arm": self.arm, "speed_tolerance_pct": 2,
                     "samples": {"clock": "u32 0x08801000", "points": "u8 0x08801004"}}
        self.report: dict[str, Any] = {
            "schema": 1, "spec": self.LINE, "effective": {"wide": "fill", "smooth": "off", "af": 0,
                "text": False, "readout": False, "notice": False, "sas": "off", "tess": "off", "twin": False},
            "unavailable": {}, "cull": True, "cull_untracked": 0, "presents": {"between": 900}}
        self.extra = ["BOOT_EVENT phase=timing_active package=pkg.60 t_ns=6",
                      f"ACE_MODE: exit ({self.LINE}; rate 60 Hz)",
                      "gegpu: Fill presented 5 pictures, 1 of them with black wings"]

    def compare(self, expected: int = 0, *, samples: str = SAMPLES, audio: str = AUDIO,
                report: bool = True, **faults: Any) -> dict[str, Any]:
        self.launches = []
        self.script = [{"lines": [*self.good_lines, self.AUDIO]},
                       {"lines": [*self.good_lines, *self.extra, audio], **faults}]

        def title(command: list[str], package: Path, env: dict[str, str], timeout: int,
                  cwd: Path) -> dict[str, Any]:
            ace = env["SR_EXPERIMENTAL_60HZ"] == "1" or env["SR_ACE"] != "off"
            self.assertEqual(env["SR_AUDIOSTAT"], "1")
            if self.plan["samples"]:
                self.assertEqual(Path(env["SR_SAMPLE_SPEC"]).read_text(encoding="utf-8"),
                                 "clock u32 0x08801000\npoints u8 0x08801004\n")
                Path(env["SR_SAMPLE_OUT"]).write_text(samples if ace else self.SAMPLES, encoding="utf-8")
            if ace and report:
                Path(env["SR_ACE_REPORT"]).write_text(json.dumps(self.report), encoding="utf-8")
            return self.fake_run(command, package, env, timeout, cwd)

        path = self.root / "result.json"
        path.unlink(missing_ok=True)
        args = ["--ace-test", str(self.write_plan(self.plan)), "--candidate", self.COMMIT, "--result", str(path)]
        with mock.patch.object(perf_attribution, "_run_measured", title):
            status = perf_attribution.main(args)
        self.assertEqual(status, expected)
        return cast("dict[str, Any]", json.loads(path.read_text(encoding="utf-8")))

    def test_same_route_real_frames_and_declared_values(self) -> None:
        result = self.compare()
        (first, stock), (second, ace) = self.launches
        self.assertEqual(first[0], second[0])
        self.assertEqual(stock["SR_PADSCRIPT"], ace["SR_PADSCRIPT"])
        self.assertEqual((stock["SR_ACE"], ace["SR_ACE"]), ("off", self.LINE))
        self.assertEqual((stock["SR_EXPERIMENTAL_60HZ"], ace["SR_EXPERIMENTAL_60HZ"]), ("0", "1"))
        self.assertEqual(result["unchecked"], [])
        self.assertTrue(result["speed"]["same"])
        self.assertEqual(result["logic"], {"points": True})
        self.assertEqual(result["Ace"]["parts"]["cull"], True)
        self.assertEqual(result["Ace"]["shape"], "21:9")
        self.assertEqual(result["Ace"]["black_wings"], 1)
        for mode in ("Authentic", "Ace"):
            # perf.c counts the same-address redraw at 9. The repeat at 8 has no row.
            # Intervals are 10, 20.001 and 40 ms. Smooth presents add no game frames.
            self.assertAlmostEqual(result[mode]["median_fps"], 1000 / 20.001)
            self.assertEqual(result[mode]["low_1pct_fps"], 25)
            self.assertEqual(result[mode]["underruns"], 0)

    def test_culling_without_a_timing_change(self) -> None:
        self.plan["hook_package"] = "pkg.clip"
        self.record["cache"]["codegen_options"]["enhancement_package_id"] = "pkg.clip"
        del self.arm["timing_package"]
        self.extra.pop(0)
        self.assertTrue(self.compare()["Ace"]["parts"]["cull"])
        self.assertEqual([env["SR_EXPERIMENTAL_60HZ"] for _, env in self.launches], ["0", "0"])

    def test_timing_alone_has_no_ace_exit_report(self) -> None:
        self.arm["ace"] = "off"
        self.extra = self.extra[:1]
        self.assertEqual(self.compare(report=False)["Ace"]["timing_package"], ["pkg.60"])

    def test_refuse_other_packages_and_bad_sample_plans_before_launch(self) -> None:
        out = self.root / "result.json"
        for change in ({"hook_package": "wrong"}, {"arm": {**self.arm, "timing_package": "other"}},
                       {"arm": {**self.arm, "ace": "v1;tier=enhanced;af=4"}},
                       {"samples": {"vblank": "u32 1"}}, {"samples": {"clock": "u32 1\nfield u32 2"}},
                       {"samples": {str(n): "u8 1" for n in range(33)}}, {"speed_tolerance_pct": -1},
                       {"speed_tolerance_pct": 100}):
            with self.subTest(change=change), self.assertRaises(perf_attribution.PerfAttributionError):
                perf_attribution.ace_test(self.write_plan({**self.plan, **change}), self.COMMIT, out)
        self.assertFalse(out.exists())

    def test_wall_time_matters_even_with_identical_samples(self) -> None:
        lines = [line.replace("wall_ns=200000000", "wall_ns=210000000")
                 for line in self.good_lines + self.extra + [self.AUDIO]]
        self.assertEqual(self.compare(1, lines=lines)["failures"], ["speed"])
        self.plan["speed_tolerance_pct"] = 10
        self.assertTrue(self.compare(lines=lines)["speed"]["same"])

    def test_low_one_percent_uses_all_of_the_tail(self) -> None:
        times = [*range(0, 1_000_000, 10_000), 1_010_000, 1_090_000]
        self.assertEqual(perf_attribution._game_rates(times),
                         {"intervals": 101, "median_fps": 100, "low_1pct_fps": 20, "longest_ms": 80})
        with self.assertRaises(perf_attribution.PerfAttributionError):
            perf_attribution._game_rates([1])

    def test_one_difference_at_a_time(self) -> None:
        for field, change in (("speed", {"samples": self.SAMPLES.replace("12,4", "12,5")}),
                              ("points", {"samples": self.SAMPLES.replace("10,2,1", "10,2,0")}),
                              ("Ace.underruns", {"audio": self.AUDIO.replace("underruns=0", "underruns=2")})):
            with self.subTest(field):
                self.assertEqual(self.compare(1, **cast("dict[str, Any]", change))["failures"], [field])
        self.extra[-1] = self.extra[-1].replace("1 of", "5 of")
        self.assertEqual(self.compare(1)["failures"], ["wide"])

    def test_missing_evidence_is_named(self) -> None:
        for field, change in (("speed", {"samples": self.SAMPLES.replace("12,4", "12,0")}),
                              ("speed", {"samples": self.SAMPLES.replace("11,3", "11,1")}),
                              ("speed", {"samples": self.SAMPLES.replace("11,3", "11,nan")}),
                              ("speed", {"samples": self.SAMPLES.replace("11,3,1\n", "")}),
                              ("points", {"samples": self.SAMPLES.replace("10,2,1", "10,2,")}),
                              ("Ace.underruns", {"audio": ""}),
                              ("Ace.underruns", {"audio": self.AUDIO.replace("active", "null")}),
                              ("Ace.underruns", {"audio": self.AUDIO.replace("pushed=100", "pushed=0")}),
                              ("Ace.report", {"report": False})):
            with self.subTest(field, change=change):
                self.assertIn(field, self.compare(2, **change)["unchecked"])
        self.plan["samples"] = {}
        self.assertCountEqual(self.compare(2)["unchecked"], ["speed", "logic"])

    def test_wrong_or_incomplete_report(self) -> None:
        for key, value in (("schema", 2), ("spec", "off"), ("effective", []), ("unavailable", None)):
            with self.subTest(key), mock.patch.dict(self.report, {key: value}):
                self.assertIn("Ace.report", self.compare(2)["unchecked"])
        self.report["cull_untracked"] = 1
        self.assertIn("cull", self.compare(2)["unchecked"])

    def test_unavailable_part_and_missing_wings(self) -> None:
        self.report.update(cull=False, unavailable={"cull": "no hook"})
        result = self.compare(2)
        self.assertIn("cull", result["unchecked"])
        self.assertFalse(result["Ace"]["parts"]["cull"])
        self.report.update(cull=True, unavailable={})
        self.extra.pop()
        self.assertIn("wide", self.compare(2)["unchecked"])

    def test_a_site_that_never_ran_is_named(self) -> None:
        self.extra.append("ENHANCEMENT_DATA_SITE_NOT_REACHED: site wait at 0x08801000 stored no value")
        self.assertEqual(self.compare(2)["unchecked"], ["ENHANCEMENT_DATA_SITE_NOT_REACHED: site wait"])

    def test_broken_run_never_passes(self) -> None:
        for fault in ({"exit_code": 7}, {"timed_out": True}):
            with self.subTest(fault=fault):
                self.assertIn("Ace.RUN_FAILED", self.compare(1, **fault)["failures"])
        result = self.compare(1, csv="bad")
        self.assertIn("Ace.fps", result["unchecked"])
        self.assertEqual(result["logic"], {"points": True})
        lines = self.good_lines + self.extra + [self.AUDIO]
        for code, old, new in (
                ("WRONG_MODE", "package=pkg.60", "package=pkg.30"),
                ("WRONG_MODE", "tier=ace", "tier=enhanced"),
                ("ROUTE_FAILED", "ROUTE_OK:", "ROUTE_FAIL:"),
                ("ROUTE_FAILED", "step=5", "step=6"),
                ("WRONG_ROUTE", "step=2", "step=3"),
                ("CLOCK_AMBIGUOUS", "paced=1", "paced=0")):
            with self.subTest(old):
                broken = [line.replace(old, new) for line in lines]
                self.assertIn("Ace." + code, self.compare(1, lines=broken)["failures"])
        for line in ("SR_PAUSE: entered test", "AUTO_LOAD: on"):
            broken = lines.copy()
            broken.insert(broken.index(self.lines[2]) + 1, line)
            self.assertIn("Ace.CLOCK_AMBIGUOUS", self.compare(1, lines=broken)["failures"])
        with mock.patch.dict(self.document["benchmark"], route_sha256="a" * 64):
            self.assertIn("Ace.WRONG_ROUTE", self.compare(1, lines=[
                line.replace(self.route_sha, "a" * 64) for line in lines])["failures"])
        self.assertIn("Ace.WRONG_BUILD", self.compare(1, pid=52)["failures"])


class TestReleaseBaseline(_PackageFixture):
    def refuses(self, code: str, change: dict[str, Any]) -> None:
        self.launches, self.script = [], [{}, change, change]
        self.out = self.root / f"captures-{len(list(self.root.iterdir()))}"
        status, out, err = self.job()
        self.assertEqual((status, out), (1, ""), err)
        self.assertIn(f"run-01: refused {code}" + (": " if ":" not in code else ""), err)
        self.assertIn("pending: ", err)
        # A refusal that repeating cannot change ends the arm; any other gets the second attempt.
        self.assertEqual(len(self.launches), 2 if code in self.FATAL else 3, code)

    def test_exact_row_and_a_refused_run_stays_out_of_every_number(self) -> None:
        # The end edge at 250 ms makes 3 flips in 150 ms: 20 FPS. The present after it comes later too.
        slow = {"lines": [line.replace("wall_ns=200000000", "wall_ns=250000000") for line in self.good_lines],
                "csv": self.frames.read_text(encoding="utf-8").replace("50.000", "150.000")}
        # 3 flips in 90 ms would be 33.33 FPS; that run was on a busy PC.
        busy = {"lines": [line.replace("wall_ns=100000000", "wall_ns=110000000") for line in self.good_lines],
                "samples": [(0, 5_000_000_000, 5.1), (5_000_000_000, 10_000_000_000, 0.0)]}
        self.plan["runs"] = 2
        self.script = [{}, {}, busy, slow]
        status, out, err = self.job()
        self.assertEqual(status, 0, err)
        self.assertIn("run-02: refused HOST_NOT_IDLE: ", err)
        self.assertEqual(len(self.launches), 4)
        lines = out.splitlines()
        self.assertEqual(lines[0], "| " + " | ".join(perf_attribution.BASELINE_COLUMNS) + " |")
        self.assertEqual(lines[2], (
            "| v0.1.0 (`cccccccccccc`) | Synthetic Tennis, TEST00001 1.01 | Authentic | three points | CPU X; GPU Y; "
            "driver 31.0; Windows 11 build 1.2; primary display 2560x1440 at 120 Hz; window 1920x1088; renderer gpu at "
            "2x; present mode FIFO, VSync requested on; SR_WINDOW_HIDDEN=1 | other programs up to 1.2% of the CPU; "
            "warm (one unmeasured run first) | 2 accepted, 1 refused | 20.00 to 30.00 | 35.00, 35.00 | 40.00, 40.00 |"))
        self.assertIn("- Synthetic Tennis, Authentic: 20.00 to 30.00 game FPS over 2 runs ([route, PC,", out)
        # The same command continues the job: nothing is launched again and the numbers are the same.
        again = self.job()
        self.assertEqual(len(self.launches), 4)
        self.assertEqual(again, (status, out, err))

    def test_the_run_gets_its_own_folder_and_no_inherited_switch(self) -> None:
        with mock.patch.dict("os.environ", {"SR_CHEATS": "1", "SR_FPS_CAP": "30", "NK_INPUT_PROFILE": "x"}):
            self.assertEqual(self.job()[0], 0)
        command, env = self.launches[1]
        run = str(next(self.out.resolve().glob("*/test00001-1-01-authentic/run-01")))
        self.assertEqual(command, [str((self.package / "game.exe").resolve()), "--root", f"{run}/memstick",
                                   str(self.package.resolve())])
        self.assertFalse({"SR_CHEATS", "SR_FPS_CAP", "NK_INPUT_PROFILE"} & env.keys())
        self.assertEqual({key: env[key] for key in env if key.startswith("SR_") and key != "SR_PERF_RUN_ID"}, {
            "SR_PERF": "1", "SR_PRESENT_TRACE": "1", "SR_PERF_JSON": str(Path(run) / "perf.json"),
            "SR_PERF_FRAMES": str(Path(run) / "frames.csv"), "SR_PERF_WINDOWS": "2-5",
            "SR_PADSCRIPT": str(self.route.resolve()), "SR_EXIT_AT_VBLANK": "900", "SR_NOVBPACE": "0",
            "SR_EXPERIMENTAL_60HZ": "0", "SR_ACE": "off",
            "SR_USER_DATA_ROOT": str(Path(run) / "user-data"), "SR_FSDIR": str(Path(run) / "fs"),
            "SR_SYSTEM_REGISTRY": str(Path(run) / "registry" / "system.json"),
            "SR_WINDOW_HIDDEN": "1", "SR_MEMSTICK": f"{run}/memstick",
            "SR_BOOT_PATH": "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN"})

    def test_every_invalid_run_is_refused_by_name(self) -> None:
        good = self.good_lines
        begin = next(i for i, line in enumerate(good) if "edge=begin" in line)
        end = next(i for i, line in enumerate(good) if "edge=end" in line)
        csv = self.frames.read_text(encoding="utf-8")

        def swap(index: int, old: str, new: str) -> dict[str, Any]:
            self.assertIn(old, good[index])
            return {"lines": [*good[:index], good[index].replace(old, new), *good[index + 1:]]}

        def insert(index: int, *new: str) -> dict[str, Any]:
            return {"lines": [*good[:index], *new, *good[index:]]}

        cases: list[tuple[str, str, dict[str, Any]]] = [
            ("cheats applied", "CHEATS_ON", insert(1, "CHEATS: cheats.ini: 1 on, 0 refused, 0 off, 0 for other discs")),
            ("cheats asked for", "CHEATS_ON", insert(1, "CHEATS: on, but SR_CHEATS_FILE names no cheat file; ...")),
            ("timing package on", "WRONG_MODE", insert(1, "BOOT_EVENT phase=timing_active package=pkg.60 t_ns=6")),
            ("Ace on", "WRONG_MODE", insert(1, "ACE_MODE: on (tier=ace, af=16, text=on)")),
            ("software fallback", "RENDER_FALLBACK",
             swap(4, "ge=gpu fallback=none", "ge=software fallback=software_ge")),
            ("no renderer line", "MEASUREMENT_REFUSED", {"lines": [*good[:4], *good[5:]]}),
            ("cold pipeline cache", "CACHE_COLD", swap(5, "loaded 4096 bytes (gpu.bin)", "none yet (gpu.bin)")),
            ("no GPU line", "MEASUREMENT_REFUSED", {"lines": good[1:]}),
            ("no window size", "SETTINGS_UNKNOWN", {"lines": [*good[:2], *good[3:]]}),
            ("fullscreen toggled", "SETTINGS_CHANGED", insert(6, "sdl3vk: fullscreen on")),
            ("VSync changed", "MEASUREMENT_REFUSED",
             insert(6, "sdl3vk: swapchain recreated: present mode MAILBOX (VSync off; x); surface offers FIFO")),
            ("log cut in the window", "TRACE_INCOMPLETE", {"lines": good[:end]}),
            ("log cut after the window", "TRACE_INCOMPLETE", {"lines": good[:-3]}),
            ("no route verdict", "ROUTE_FAILED", {"lines": good[:-2]}),
            ("route failed", "ROUTE_FAILED", {"lines": [*good, "ROUTE_FAIL: step 6"]}),
            ("a present is missing", "TRACE_INCOMPLETE", {"lines": [*good[:end - 1], *good[end:]]}),
            ("frame rows cut", "TRACE_INCOMPLETE", {"csv": csv.rsplit("\n", 2)[0] + "\n"}),
            ("frame row cut in half", "TRACE_INCOMPLETE", {"csv": csv[:-20]}),
            ("fast-forward in the window", "CLOCK_AMBIGUOUS", swap(end, "clock_epoch=0", "clock_epoch=1")),
            ("turbo", "CLOCK_AMBIGUOUS", swap(begin, "paced=1", "paced=0")),
            ("clock ran backwards", "CLOCK_AMBIGUOUS", swap(end, "wall_ns=200000000", "wall_ns=100000000")),
            ("frame times outside the window", "CLOCK_AMBIGUOUS", swap(end, "wall_ns=200000000", "wall_ns=150000000")),
            ("first present may be a repeat", "CLOCK_AMBIGUOUS", {"lines": [*good[:begin - 1], *good[begin:]]}),
            ("redraw could be either present", "CLOCK_AMBIGUOUS",
             insert(good.index(present_line(10, BUF_A)), present_line(9, BUF_B))),
            ("paused", "PAUSED", insert(begin + 1, *TestBenchmarkWindows.pause_log())),
            ("other route steps", "WRONG_ROUTE", swap(end, "step=5", "step=4")),
            ("crash", "RUN_FAILED", {"exit_code": 3}),
            ("time limit", "RUN_FAILED", {"exit_code": 1, "timed_out": True}),
            ("busy PC", "HOST_NOT_IDLE: other programs used up to 5.10%", {"samples": [(0, 5_000_000_000, 5.1)]}),
            ("load not measured", "HOST_NOT_IDLE: the load of other programs was not measured", {"samples": []}),
            ("another process", "MEASUREMENT_REFUSED", {"pid": 52}),
        ]
        for name, code, change in cases:
            with self.subTest(name):
                self.refuses(code, change)
        self.set_frames([(9, 1, "50.000"), (12, 3, "100.000")])
        self.refuses("NO_INTERVAL", {"lines": [*good[:begin + 1], present_line(9, BUF_B), *good[end:]]})

    def test_ace_needs_its_own_timing_package(self) -> None:
        line = "v1;tier=ace;af=16"
        self.arm.update(mode="Ace", timing_package="pkg.60", ace=line)
        timing = "BOOT_EVENT phase=timing_active package=pkg.60 t_ns=6"
        on, ended = "ACE_MODE: on (tier=ace, af=16)", f"ACE_MODE: exit ({line}; rate 60 Hz)"
        for name, extra in (
                ("another package", [timing.replace("60", "61"), on, ended]), ("no package", [on, ended]),
                ("Ace features off", [timing]), ("no exit line", [timing, on]),
                ("a feature the plan does not name", [timing, on, ended.replace("af=16", "af=16;load=fast")]),
                ("a feature that did not start", [timing, on, "ACE_MODE: af unavailable (no device)", ended])):
            with self.subTest(name):
                self.refuses("WRONG_MODE", {"lines": [*extra, *self.good_lines]})
        self.good_lines += [timing, on, ended]
        self.out, self.script = self.root / "ace", []
        status, out, err = self.job()
        self.assertEqual(status, 0, err)
        self.assertIn("| Ace, `pkg.60`, line `v1;tier=ace;af=16` |", out)
        env = self.launches[-1][1]
        self.assertEqual((env["SR_EXPERIMENTAL_60HZ"], env["SR_ACE"]), ("1", line))

    def test_the_row_states_what_the_run_recorded(self) -> None:
        self.arm["env"].update(SR_VSYNC="0", SR_PADSCRIPT_READ_BUDGET="6700", SR_PRESENT_SCALING="bilinear")
        self.good_lines[1] = ("sdl3vk: swapchain created: present mode MAILBOX (VSync off; the surface offers MAILBOX, "
                              "which does not tear); surface offers FIFO MAILBOX")
        self.good_lines.pop(3)  # A scale of 1 has no line.
        status, out, err = self.job()
        self.assertEqual(status, 0, err)
        self.assertIn("renderer gpu at 1x; present mode MAILBOX, VSync requested off; "
                      "SR_PADSCRIPT_READ_BUDGET=6700; SR_PRESENT_SCALING=bilinear; SR_VSYNC=0; "
                      "SR_WINDOW_HIDDEN=1 |", out)
        self.assertNotIn("memstick", out)
        self.facts["driver"] = ""
        self.refuses("SETTINGS_UNKNOWN", {})

    def test_a_package_of_another_game_or_disc_is_refused(self) -> None:
        for change in ({"title": {"display_name": "Synthetic Golf"}},
                       {"title_input_identity": {"disc": {"id": "TEST00002", "disc_version": "1.01"}}},
                       {"title_input_identity": {"disc": {"id": "TEST00001", "disc_version": "1.00"}}}):
            with self.subTest(change), mock.patch.dict(self.record, change):
                status, out, err = self.job(check=True)
                self.assertEqual((status, out), (2, ""))
                self.assertIn("error: WRONG_GAME: ", err)

    def test_an_arm_short_of_its_runs_gets_no_row_and_its_runs_keep_counting(self) -> None:
        bad = {"exit_code": 3}
        self.plan["runs"] = 3
        self.script = [{}, {}, *[bad] * 5]
        status, out, err = self.job()
        self.assertEqual((status, out, len(self.launches)), (1, "", 7))
        self.assertIn("1 of 3 runs accepted, 5 refused, so no row", err)
        # Asking for fewer runs is another plan: it starts again and names the earlier runs.
        self.plan["runs"] = 1
        status, out, err = self.job()
        self.assertEqual((status, len(self.launches)), (0, 9), err)
        self.assertIn("| 1 accepted, 0 refused; 6 more under another plan |", out)
        self.assertEqual(len(list(self.out.glob("*/baseline.json"))), 2)

    def test_each_run_starts_from_the_seed_and_only_the_pipeline_cache_is_handed_on(self) -> None:
        self.plan["runs"] = 2
        self.assertEqual(self.job()[0], 0)
        self.assertEqual(self.caches, ["", "run 1", "run 2"])
        for name, value in (
                ("SR_MEMSTICK", None), ("SR_MEMSTICK", ""), ("SR_MEMSTICK", "memstick"),
                ("SR_MEMSTICK", str(self.root)), ("SR_MEMSTICK", "{package}/memstick"), ("SR_MEMSTICK", "{run}"),
                ("SR_MEMSTICK", "{run}/../memstick"), ("SR_MEMSTICK", "x{run}/memstick"),
                ("SR_SAVES_CLAIMS", str(self.root)), ("SR_CODE_CAPTURE", "captured"), ("SR_NOT_KNOWN", "{package}/x")):
            env = {key: text for key, text in {**self.arm["env"], name: value}.items() if text is not None}
            with self.subTest(name=name, value=value), mock.patch.dict(self.arm, {"env": env}):
                status, out, err = self.job(check=True)
                self.assertEqual((status, out), (2, ""))
                self.assertIn(f"{name} needs a place below {{run}}/", err)
        # A copy that is not the seed never starts.
        self.launches, self.out, copytree = [], self.root / "bad-copy", perf_attribution.shutil.copytree

        def careless(source: Path, target: Path, *args: Any, **options: Any) -> Any:
            result = copytree(source, target, *args, **options)
            (Path(target) / "left-over").write_text("x", encoding="utf-8")
            return result

        with mock.patch.object(perf_attribution.shutil, "copytree", careless):
            status, out, err = self.job()
        self.assertEqual((status, out, self.launches), (1, "", []))
        self.assertIn("refused INPUT_CHANGED: the run's folder is not a copy of the seed", err)

    def test_every_file_the_package_records_is_compared_before_each_launch(self) -> None:
        image = self.package / "game_image.bin"
        real, self.plan["runs"] = self.fake_run, 2

        def change_after_the_first(*args: Any) -> dict[str, Any]:
            result = real(*args)
            if len(self.launches) == 2:
                image.write_bytes(b"synthetic imagE")
            return result

        with mock.patch.object(self, "fake_run", change_after_the_first):
            status, out, err = self.job()
        self.assertEqual((status, out, len(self.launches)), (1, "", 2))
        self.assertIn("run-02: refused WRONG_BUILD: game_image.bin is not the file", err)
        self.assertIn("error: WRONG_BUILD: game_image.bin", self.job(check=True)[2])
        image.write_bytes(b"synthetic image")
        self.assertEqual(self.job(check=True)[0], 0)
        for change, said in (({"game_image.bin": ""}, "lacks game_image.bin"), ({"../plan.json": "0"}, "../plan.json"),
                             ({"modules/a.prx": "0"}, "modules/a.prx")):
            with self.subTest(said), mock.patch.dict(self.recorded, change):
                err = self.job(check=True)[2]
                self.assertIn("error: WRONG_BUILD: ", err)
                self.assertIn(said, err)

    def test_runs_without_a_launch_record_stop_the_job(self) -> None:
        self.assertEqual(self.job()[0], 0)
        record = self.out / "launches.jsonl"
        lines = record.read_text(encoding="utf-8")
        self.plan["runs"] = 2
        for text in ("", lines.splitlines()[0] + "\n"):
            record.write_text(text, encoding="utf-8")
            status, out, err = self.job()
            self.assertEqual((status, out, len(self.launches)), (2, "", 2))
            self.assertIn("error: CAPTURE_CHANGED: ", err)
        record.rename(record.with_name("launches.jsonl.away"))
        self.assertIn("error: CAPTURE_CHANGED: ", self.job()[2])
        record.write_text(lines, encoding="utf-8")
        self.assertIn("| 2 accepted, 0 refused; 1 more under another plan |", self.job()[1])

    def test_a_changed_starting_state_is_never_mixed(self) -> None:
        save = self.root / "seed" / "memstick" / "save"
        self.plan["runs"] = 2
        real = self.fake_run

        def change_after_the_first(*args: Any) -> dict[str, Any]:
            result = real(*args)
            if len(self.launches) == 2:
                save.write_text("other", encoding="utf-8")
            return result

        with mock.patch.object(self, "fake_run", change_after_the_first):
            status, out, err = self.job()
        self.assertEqual((status, out, len(self.launches)), (1, "", 2))
        self.assertIn("run-02: refused INPUT_CHANGED: ", err)
        # With the first state back the same baseline continues.
        save.write_text("start", encoding="utf-8")
        status, out, err = self.job()
        self.assertEqual((status, len(self.launches)), (0, 4), err)
        self.assertIn("| 2 accepted, 0 refused |", out)
        # A new state between two jobs is another baseline.
        (save.parent / "extra").write_text("x", encoding="utf-8")
        self.assertIn("2 accepted, 0 refused; 2 more under another plan", self.job()[1])

    def test_failed_warm_up_other_settings_and_deleted_runs(self) -> None:
        for change, said in (({"exit_code": 3}, "exited with 3"), ({"exit_code": 1, "timed_out": True}, "time limit")):
            self.launches, self.script, self.out = [], [change, change], self.root / f"warm-{said[-1]}"
            status, out, err = self.job()
            self.assertEqual((status, out, len(self.launches)), (1, "", 2))
            self.assertRegex(err, f"warmup-01: refused RUN_FAILED: .*{said}")
        self.launches, self.out, self.plan["runs"] = [], self.root / "mixed", 2
        other = {"lines": [line.replace("scale 2x", "scale 3x") for line in self.good_lines]}
        self.script = [{}, {}, other, {}]
        status, out, err = self.job()
        self.assertIn("run-02: refused NOT_COMPARABLE: ", err)
        self.assertIn("| 2 accepted, 1 refused |", out)
        # A run whose folder is gone was still launched.
        folder = next(self.out.glob("*/*/run-02"))
        folder.rename(self.root / "moved-away")
        self.assertIn("| 2 accepted, 1 refused |", self.job()[1])

    def test_a_warm_up_that_misses_the_route_or_the_window_is_made_again(self) -> None:
        """#5601: such a run ends with status 0 at SR_EXIT_AT_VBLANK, but it warmed nothing up."""
        for i, (missing, code) in enumerate((("ROUTE_OK", "ROUTE_FAILED"), ("edge=begin", "TRACE_INCOMPLETE"),
                                             ("edge=end", "TRACE_INCOMPLETE"))):
            with self.subTest(missing=missing):
                short = {"lines": [line for line in self.good_lines if missing not in line]}
                self.launches, self.script, self.out = [], [short], self.root / f"short-warm-{i}"
                status, out, err = self.job()
                self.assertEqual((status, len(self.launches)), (0, 3), err)
                self.assertIn(f"warmup-01: refused {code}: the warm-up run ", err)
                self.assertIn("| 1 accepted, 1 refused |", out)
                self.assertEqual({path.name for path in self.out.glob("*/*/*-[0-9][0-9]")},
                                 {"warmup-01", "warmup-02", "run-01"})
                # Read again from launches.jsonl, the refused warm-up still counts and nothing starts.
                self.assertEqual(self.job(), (status, out, err))
                self.assertEqual(len(self.launches), 3)

    def test_interrupted_or_unwritable_jobs_end_with_a_message(self) -> None:
        with mock.patch.object(self, "fake_run", mock.Mock(side_effect=KeyboardInterrupt)):
            status, out, err = self.job()
        self.assertEqual((status, out), (130, ""))
        self.assertIn("start the same command again", err)
        self.assertNotIn("Traceback", err)
        status, out, err = self.job()
        self.assertEqual(status, 0, err)
        self.assertIn("| 1 accepted, 1 refused |", out)
        self.out = self.root / "a-file"
        self.out.write_text("x", encoding="utf-8")
        status, out, err = self.job()
        self.assertEqual((status, out), (2, ""))
        self.assertIn("error: OUTPUT_FAILED: ", err)

    def test_another_build_is_refused_before_anything_starts(self) -> None:
        source = self.record["runtime"]["source_commit"]
        for change in ({"commit": "d" * 40}, {"commit": None}, {"origin": "git"}):
            with self.subTest(change), mock.patch.dict(source, change):
                status, out, err = self.job()
                self.assertEqual((status, out), (2, ""))
                self.assertIn("error: WRONG_BUILD: ", err)
        (self.package / "game.exe").write_bytes(b"synthetic runtimE")
        self.assertIn("WRONG_BUILD", self.job()[2])
        self.assertEqual(self.launches, [])

    def test_an_edited_or_copied_saved_run_is_refused(self) -> None:
        self.assertEqual(self.job()[0], 0)
        run = next(self.out.glob("*/*/run-01"))
        evidence = json.loads((run / "evidence.json").read_text(encoding="utf-8"))
        for key, value, code in (("operator_source_commit", "d" * 40, "WRONG_BUILD"),
                                 ("run_id", "baseline-1", "CAPTURE_CHANGED"),
                                 ("present_trace_sha256", "0" * 64, "CAPTURE_CHANGED")):
            with self.subTest(key):
                (run / "evidence.json").write_text(json.dumps({**evidence, key: value}), encoding="utf-8")
                self.assertIn(f"run-01: refused {code}: ", self.job()[2])
        (self.out / "launches.jsonl").write_text("{", encoding="utf-8")
        self.assertIn("error: CAPTURE_CHANGED: ", self.job()[2])

    def test_the_check_reads_the_plan_and_launches_nothing(self) -> None:
        # The player gives the loose content roots as a table: folder, mount, precedence and two more columns.
        self.arm["env"]["SR_LOOSE_CONTENT_ROOTS"] = f"{self.root}\t\t0\t1\t0\n"
        status, out, _ = self.job(check=True)
        self.assertEqual((status, self.launches), (0, []))
        self.assertIn("nothing was launched", out)
        good = self.arm["env"]
        for where, change, said in (
                (self.plan, {"runs": 0}, "1 to 20 runs"), (self.plan, {"extra": 1}, "needs exactly"),
                (self.plan, {"release": "a | b"}, "plan.release"), (self.arm, {"route": "C:\\captures"}, ".route"),
                (self.arm, {"route": "/srv/someone/x"}, ".route"),
                (self.arm, {"route": "from /run/media/someone/x"}, ".route"),
                (self.arm, {"arguments": ["{package}/none.bin"]}, "none.bin does not exist"),
                (self.arm, {"env": {**good, "PSP_ISO": str(self.root / "none.iso")}}, "none.iso does not exist"),
                (self.arm, {"ace": "v1;tier=ace"}, "mode is"), (self.arm, {"mode": "Ace"}, "mode is"),
                (self.arm, {"timing_package": "pkg.60"}, "mode is"), (self.arm, {"window": [5, 2]}, ".window"),
                (self.arm, {"exit_at_vblank": 0}, "exit_at_vblank"), (self.arm, {"pad": "missing.route"}, "pad route"),
                (self.plan, {"arms": [self.arm, self.arm]}, "twice"),
                *((self.arm, {"env": {**good, name: value}}, f"{name} is set by the baseline itself")
                  for name, value in (("SR_CHEATS", "1"), ("SR_DETERMINISTIC_CLOCK", "1"), ("SR_RECORD", "{run}/x"),
                                      ("SR_REPLAY", "{run}/x"), ("SR_LOADSTATE", "{run}/x"),
                                      ("SR_EXIT_AT_VBLANK", "1"), ("SR_ACE", "off"), ("SR_PERF_FRAMES", "{run}/x"),
                                      ("SR_USER_DATA_ROOT", "{run}/x"), ("SR_SYSTEM_REGISTRY", "{run}/x"),
                                      ("SR_FSDIR", "{run}/fs"), ("SR_NICKNAME", "someone")))):
            with self.subTest(change), mock.patch.dict(where, change):
                status, out, err = self.job(check=True)
                self.assertEqual((status, out), (2, ""))
                self.assertIn("error: PLAN_INVALID: ", err)
                self.assertIn(said, err)

    def test_captures_never_go_into_a_checkout(self) -> None:
        self.out = ROOT / "docs" / "captures"
        with mock.patch.object(perf_attribution, "inside_tracked_checkout", return_value=True) as inside:
            status, _, err = self.job()
        inside.assert_called_once_with(self.out)
        self.assertEqual((status, self.launches), (2, []))
        self.assertIn("private", err)

    def test_host_load_covers_the_window_only(self) -> None:
        second = 1_000_000_000
        scan = perf_attribution._Scan()
        scan.benchmarks = [("PERF_LOAD", {"wall_ns": 12 * second}), ("PERF_LOAD", {"wall_ns": 18 * second})]
        spans = [(at * second, (at + 5) * second) for at in range(0, 30, 5)]

        def state(loads: list[float], skip: int = -1) -> str:
            samples = [(*span, load) for i, (span, load) in enumerate(zip(spans, loads, strict=True)) if i != skip]
            return cast("str", perf_attribution._host_observation({"elapsed_ns": 30 * second, "samples": samples},
                                                                  scan)["state"])

        # The samples from 10 s to 25 s count: the perf clock starts a little after the process.
        self.assertEqual(state([90, 90, 5, 5, 5, 90]), "idle")
        for index in (2, 3, 4):
            loads = [0.0] * 6
            loads[index] = 5.1
            self.assertEqual(state(loads), "busy")
        for skip in (2, 3):
            self.assertEqual(state([0.0] * 6, skip), "unknown")

    def test_the_players_own_work_is_not_other_load(self) -> None:
        # In each second the PC has 10 processor seconds: 6 are busy, 5.8 of them the player's.
        clock = {"now": 0.0}

        class Player:
            pid, returncode = 51, 0

            def poll(self) -> int | None:
                return 0 if clock["now"] >= 3 else None

            def wait(self, timeout: float | None = None) -> int:
                if timeout is not None:
                    clock["now"] += 1
                    if clock["now"] < 3:
                        raise subprocess.TimeoutExpired("player", timeout)
                return 0

        with (mock.patch.object(perf_attribution.subprocess, "Popen", return_value=Player()),
              mock.patch.object(perf_attribution, "_host_cpu", lambda: (6 * clock["now"], 10 * clock["now"])),
              mock.patch.object(perf_attribution, "_process_cpu", lambda process: 5.8 * clock["now"]),
              mock.patch.object(perf_attribution.time, "perf_counter_ns", lambda: int(clock["now"] * 5e9))):
            samples = perf_attribution._run_measured(["player"], self.root, {}, 60, self.root)["samples"]
        self.assertEqual([round(load, 6) for _, _, load in samples], [2.0, 2.0, 2.0])

    @unittest.skipUnless(sys.platform == "win32", "the release baseline reads the PC from Windows")
    def test_windows_names_the_pc(self) -> None:
        facts = perf_attribution._host_facts("no such adapter")
        self.assertTrue(facts["cpu"])
        self.assertRegex(facts["os"], r"^Windows \d+ build \d+\.\d+$")
        self.assertRegex(facts["display"], r"^(\d+x\d+ at \d+ Hz)?$")
        self.assertEqual(facts["driver"], "")

    def test_real_process_is_timed_sampled_and_stopped(self) -> None:
        with mock.patch.object(perf_attribution, "BASELINE_SAMPLE_SECONDS", 0.2):
            run = perf_attribution._run_measured(
                [sys.executable, "-c", "import sys, time; time.sleep(0.7); print('x', file=sys.stderr); sys.exit(3)"],
                self.root, dict(os.environ), 60, self.root)
            self.assertEqual((run["exit_code"], run["timed_out"]), (3, False))
            self.assertEqual((self.root / "stderr.log").read_text(encoding="utf-8"), "x\n")
            self.assertGreaterEqual(run["elapsed_ns"], 700_000_000)
            samples = run["samples"]
            if sys.platform == "win32":
                self.assertGreaterEqual(len(samples), 2)
                self.assertEqual(samples[0][0], 0)
                self.assertTrue(all(a[1] == b[0] for a, b in pairwise(samples)))
                self.assertTrue(all(0 <= load <= 100 for _, _, load in samples))
            else:
                self.assertEqual(samples, [])  # Not measured, so a run there is refused.
            run = perf_attribution._run_measured([sys.executable, "-c", "import time; time.sleep(60)"],
                                                 self.root, dict(os.environ), 1, self.root)
        self.assertTrue(run["timed_out"])
        self.assertNotEqual(run["exit_code"], 0)
        self.assertLess(run["elapsed_ns"], 30_000_000_000)

    def test_run_state_lines_are_the_ones_the_runtime_prints(self) -> None:
        def text(path: str) -> str:
            return (ROOT / path).read_text(encoding="utf-8")

        timing = c_literal_run(hle_sources.text(ROOT), '"BOOT_EVENT phase=timing_active').replace("%s", "pkg.60")
        pattern = perf_attribution.RUN_STATE_PATTERN
        self.assertEqual(pattern.match(timing)["timing_package"], "pkg.60")
        shape = '"BOOT_EVENT phase=render_path presenter='
        path = c_literal_run(text("src/core/nk_shared_helpers.c"), shape) % ("vulkan", "gpu", "none", "", "")
        self.assertEqual(pattern.match(path)["render_path"], "presenter=vulkan ge=gpu fallback=none")
        ace, window = text("src/rt/ace.c"), text("src/rt/gpu_sdl3vk/sdl3vk.c")
        renderer = text("src/rt/gpu_sdl3vk/ge_gpu.c")
        self.assertIn('"ACE_MODE: on (tier=', ace)
        for name, source, literal, values, expected in (
                ("ace_line", ace, '"ACE_MODE: exit (', ("v1;af=4;load=fast", "60 Hz"), "v1;af=4;load=fast"),
                ("ace_unavailable", ace, '"ACE_MODE: %s unavailable (', ("af", "why"), "af"),
                ("gpu", window, '"sdl3vk: using %s', ("GPU Y 3080",), "GPU Y 3080"),
                ("picture", window, '"sdl3vk: init ok (', (1920, 1080, 44, "none"), "1920x1080"),
                ("fullscreen_change", window, '"sdl3vk: fullscreen %s\\n', ("on",), "on"),
                ("present_mode", window, '"sdl3vk: swapchain %s: present mode', ("created", "FIFO", "VSync on"),
                 "FIFO (VSync on"),
                ("scale", renderer, '"gegpu: render scale %dx (', (3, 1440, 816), "3x"),
                ("pipeline_cache", renderer, '"gegpu: pipeline cache: loaded ', (4096, "gpu.bin"), "loaded")):
            with self.subTest(name):
                printed = c_literal_run(source, literal).removesuffix("\\n")
                printed = printed.replace("%u", "%d").replace("%z", "%") % values
                self.assertEqual(pattern.match(printed)[name], expected)
        cheats = text("src/rt/cheats.c")
        body = cheats[cheats.index("void sr_cheats_init(void)"):cheats.index("void sr_cheats_vblank(void)")]
        # Each way out of a run with cheats on says so on a CHEATS: line.
        self.assertGreaterEqual(body.count('"CHEATS: '), 6)


class TestCli(unittest.TestCase):
    def _write_run(self, directory: Path, name: str, f_values: list[int], doc: dict[str, Any] | None = None,
                   extra: list[str] | None = None) -> tuple[Path, Path]:
        sub = directory / name
        sub.mkdir()
        perf = write_summary(sub, doc if doc is not None else summary_doc())
        log = write_log(sub, alternating_frames(f_values) + (extra or []))
        return perf, log

    def test_markdown_report_has_well_formed_tables(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            perf, log = self._write_run(directory, "run", [10, 12, 15, 17, 18, 20],
                                        extra=[perf_line(1000.0, 500.0), attrib_line(100.0, 10.0)])
            completed = run_cli("--perf", str(perf), "--stderr", str(log))
        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertIn("## Definitions", completed.stdout)
        self.assertIn("## Vblanks per new frame", completed.stdout)
        # A table is a run of consecutive lines that start with "|": header, separator, rows.
        blocks: list[list[str]] = []
        current: list[str] = []
        for line in completed.stdout.splitlines():
            if line.startswith("|"):
                current.append(line)
            elif current:
                blocks.append(current)
                current = []
        if current:
            blocks.append(current)
        self.assertGreaterEqual(len(blocks), 4)
        for block in blocks:
            with self.subTest(header=block[0]):
                cells = block[0].count("|") - 1
                self.assertEqual(block[1], "|" + " --- |" * cells)
                self.assertGreater(len(block), 2)
                for row in block:
                    self.assertEqual(row.count("|") - 1, cells)
        self.assertNotIn("warning:", completed.stderr)

    def test_json_report_carries_the_schema_and_the_numbers(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            perf, log = self._write_run(directory, "run", [10, 12, 15])
            completed = run_cli("--perf", str(perf), "--stderr", str(log), "--format", "json")
        self.assertEqual(completed.returncode, 0, completed.stderr)
        document = json.loads(completed.stdout)
        self.assertEqual(document["schema"], perf_attribution.SCHEMA)
        self.assertEqual(document["presents"]["new_frames"], 3)
        self.assertEqual(document["vblank_intervals"]["median"], 2.5)
        self.assertEqual(document["vblank_intervals"]["intervals"], 2)

    def test_diff_reports_both_runs_and_the_difference(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            perf_a, log_a = self._write_run(directory, "a", [0, 2, 4, 6])
            perf_b, log_b = self._write_run(directory, "b", [0, 3, 6, 9])
            json_run = run_cli("--diff", str(perf_a), str(log_a), str(perf_b), str(log_b), "--format", "json")
            markdown_run = run_cli("--diff", str(perf_a), str(log_a), str(perf_b), str(log_b))
        self.assertEqual(json_run.returncode, 0, json_run.stderr)
        document = json.loads(json_run.stdout)
        self.assertEqual(document["schema"], perf_attribution.DIFF_SCHEMA)
        self.assertEqual(document["a"]["vblank_intervals"]["median"], 2.0)
        self.assertEqual(document["b"]["vblank_intervals"]["median"], 3.0)
        self.assertEqual(document["delta"]["vblank_intervals.median"], 1.0)
        self.assertEqual(document["delta"]["presents.new_frames"], 0)
        self.assertEqual(markdown_run.returncode, 0, markdown_run.stderr)
        self.assertIn("| Metric | A | B | B - A |", markdown_run.stdout)
        self.assertIn("| Median (p50) | 2.00 | 3.00 | +1.00 |", markdown_run.stdout)

    def test_warnings_go_to_stderr_and_the_exit_status_stays_zero(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            perf, log = self._write_run(directory, "run", [1, 2, 3], extra=["HOST_PRESENT_SUBMITTED bad"])
            completed = run_cli("--perf", str(perf), "--stderr", str(log), "--format", "json")
        self.assertEqual(completed.returncode, 0)
        self.assertIn("warning: 1 malformed HOST_PRESENT_SUBMITTED", completed.stderr)
        self.assertEqual(json.loads(completed.stdout)["presents"]["malformed_lines"], 1)

    def test_bad_summary_exits_two_with_a_message_and_no_report(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            doc = summary_doc()
            doc["schema"] = "nakagawa-perf-v0"
            perf, log = self._write_run(directory, "run", [1, 2], doc=doc)
            completed = run_cli("--perf", str(perf), "--stderr", str(log))
        self.assertEqual(completed.returncode, 2)
        self.assertEqual(completed.stdout, "")
        self.assertTrue(completed.stderr.startswith("error: "), completed.stderr)

    def test_missing_input_exits_two(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            completed = run_cli("--perf", str(directory / "no.json"), "--stderr", str(directory / "no.log"))
        self.assertEqual(completed.returncode, 2)
        self.assertEqual(completed.stdout, "")
        self.assertTrue(completed.stderr.startswith("error: "), completed.stderr)

    def test_usage_errors_exit_two(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            path = str(Path(scratch) / "x")
            only_perf = run_cli("--perf", path)
            diff_and_perf = run_cli("--diff", path, path, path, path, "--perf", path)
        self.assertEqual(only_perf.returncode, 2)
        self.assertIn("--perf and --stderr are both required", only_perf.stderr)
        self.assertEqual(diff_and_perf.returncode, 2)
        self.assertIn("--diff takes four paths", diff_and_perf.stderr)


if __name__ == "__main__":
    unittest.main()
