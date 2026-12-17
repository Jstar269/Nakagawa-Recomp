# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from __future__ import annotations

import contextlib
import io
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

try:
    import ge_flight_overhead as g
except ModuleNotFoundError:
    from tools import ge_flight_overhead as g


def bench_text(scene: int, prims: int, fb: str = "00ff", check: bool = True) -> str:
    lines = []
    if check:
        lines.append(
            "GE_FLIGHT_BENCH flavour=linked class_check calls=20000000 "
            "ns_per_call_x1000=1800 sink=0"
        )
    lines.append(
        f"GE_FLIGHT_BENCH flavour=x workload=scene prims=0 rounds=3 "
        f"ns_per_list_median={scene} ns_per_list_min=1 fb_hash={fb}"
    )
    lines.append(
        f"GE_FLIGHT_BENCH flavour=x workload=prims prims=1024 rounds=3 "
        f"ns_per_list_median={prims} ns_per_list_min=1 fb_hash={fb}"
    )
    return "noise line\n" + "\n".join(lines) + "\n"


class ParseTests(unittest.TestCase):
    def test_parse_reads_every_workload_and_ignores_other_lines(self) -> None:
        parsed = g.parse_bench(bench_text(10, 20))
        self.assertEqual(set(parsed), {"class_check", "scene", "prims"})
        self.assertEqual(parsed["prims"]["ns_per_list_median"], "20")
        self.assertEqual(parsed["class_check"]["ns_per_call_x1000"], "1800")

    def test_parse_refuses_a_duplicate_workload(self) -> None:
        with self.assertRaises(ValueError):
            g.parse_bench(bench_text(1, 2) + bench_text(1, 2))

    def test_parse_refuses_a_line_without_a_workload(self) -> None:
        with self.assertRaises(ValueError):
            g.parse_bench("GE_FLIGHT_BENCH flavour=x foo=1\n")

    def test_flight_symbols_are_listed_once(self) -> None:
        text = "         U sr_flight_record\n         U sr_flight_record\n  U sr_flight_class_enabled\n"
        self.assertEqual(g.undefined_flight_symbols(text), ["sr_flight_class_enabled", "sr_flight_record"])
        self.assertEqual(g.undefined_flight_symbols("T ge_run_list\n"), [])

    def test_parse_ignores_midline_marker_and_preserves_equals_in_values(self) -> None:
        """Bench parsing must ignore mid-line log noise and keep '=' inside field values."""
        text = (
            "prefix GE_FLIGHT_BENCH workload=ignored prims=0\n"
            "GE_FLIGHT_BENCH workload=scene tag=a=b prims=0\n"
        )
        parsed = g.parse_bench(text)
        self.assertEqual(set(parsed), {"scene"})
        self.assertEqual(parsed["scene"]["tag"], "a=b")

    def test_flight_symbols_require_word_boundary(self) -> None:
        """Unrelated symbols containing sr_flight_ as a substring must not fail the absent check."""
        text = "         U helper_sr_flight_stub\n         T my_sr_flight_init\n"
        self.assertEqual(g.undefined_flight_symbols(text), [])


class StatisticsTests(unittest.TestCase):
    def test_interval_is_deterministic_and_brackets_the_median(self) -> None:
        diffs = [5.0, -3.0, 2.0, 8.0, -1.0, 4.0]
        first = g.bootstrap_interval(diffs)
        self.assertEqual(first, g.bootstrap_interval(diffs))
        self.assertLessEqual(first[0], 3.0)
        self.assertGreaterEqual(first[1], 3.0)

    def test_constant_difference_has_a_degenerate_interval(self) -> None:
        self.assertEqual(g.bootstrap_interval([7.0] * 4), (7.0, 7.0))

    def test_identical_runs_are_not_distinguishable(self) -> None:
        run = g.parse_bench(bench_text(100, 200))
        report = g.summarize({"linked": [run, run], "absent": [run, run]}, "ns_per_list_median")
        self.assertTrue(any("scene" in line and "not distinguishable" in line for line in report))
        self.assertTrue(any(line.startswith("class_check: 1.800 ns") for line in report))

    def test_a_consistent_slowdown_is_reported_as_a_difference(self) -> None:
        slow = [g.parse_bench(bench_text(150 + i, 200)) for i in range(5)]
        fast = [g.parse_bench(bench_text(100 + i, 200, check=False)) for i in range(5)]
        report = g.summarize({"linked": slow, "absent": fast}, "ns_per_list_median")
        scene = next(line for line in report if line.startswith("scene"))
        self.assertIn("linked slower", scene)
        self.assertIn("delta=[+50, +50]", scene)

    def test_a_consistent_speedup_is_not_called_a_saving(self) -> None:
        fast = [g.parse_bench(bench_text(100 + i, 200)) for i in range(5)]
        slow = [g.parse_bench(bench_text(150 + i, 200, check=False)) for i in range(5)]
        scene = next(
            line
            for line in g.summarize({"linked": fast, "absent": slow}, "ns_per_list_median")
            if line.startswith("scene")
        )
        self.assertIn("linked faster (code layout or drift", scene)

    def test_different_pixels_refuse_the_comparison(self) -> None:
        a = g.parse_bench(bench_text(100, 200, fb="aa"))
        b = g.parse_bench(bench_text(100, 200, fb="bb"))
        with self.assertRaises(ValueError):
            g.summarize({"linked": [a], "absent": [b]}, "ns_per_list_median")

    def test_unequal_run_counts_are_refused(self) -> None:
        run = g.parse_bench(bench_text(1, 2))
        with self.assertRaises(ValueError):
            g.summarize({"linked": [run, run], "absent": [run]}, "ns_per_list_median")

    def test_a_bench_with_no_workload_is_refused(self) -> None:
        empty = g.parse_bench("noise line\n")
        with self.assertRaisesRegex(ValueError, "no workload"):
            g.summarize({"linked": [empty, empty], "absent": [empty, empty]}, "ns_per_list_median")

    def test_a_workload_missing_from_a_later_run_is_named(self) -> None:
        full = g.parse_bench(bench_text(100, 200))
        partial = {name: fields for name, fields in full.items() if name != "prims"}
        with self.assertRaisesRegex(ValueError, "absent run 2"):
            g.summarize({"linked": [full, full], "absent": [full, partial]}, "ns_per_list_median")

    def test_bootstrap_interval_refuses_empty_diffs(self) -> None:
        """Empty difference lists must raise the explicit 'no differences' ValueError."""
        with self.assertRaisesRegex(ValueError, "no differences"):
            g.bootstrap_interval([])

    def test_bootstrap_interval_respects_custom_seed(self) -> None:
        """Callers passing an explicit seed rely on it controlling the bootstrap RNG stream."""
        diffs = [float(i * i) for i in range(1, 21)]
        first = g.bootstrap_interval(diffs, seed=1)
        second = g.bootstrap_interval(diffs, seed=4)
        self.assertEqual(first, g.bootstrap_interval(diffs, seed=1))
        self.assertNotEqual(first, second)

    def test_bootstrap_interval_uses_full_sample_95_percent_bounds(self) -> None:
        """The 95% median interval must resample full size (narrower than raw extremes, wider than IQR)."""
        diffs = [-100.0, -10.0, -5.0, -2.0, 0.0, 2.0, 5.0, 10.0, 100.0]
        low, high = g.bootstrap_interval(diffs)
        self.assertGreater(low, -100.0)
        self.assertLess(high, 100.0)
        self.assertLessEqual(low, -5.0)
        self.assertGreaterEqual(high, 5.0)

    def test_summarize_refuses_empty_runs_and_names_unequal_count_error(self) -> None:
        """summarize must reject zero runs and report unequal counts with its explicit message."""
        with self.assertRaisesRegex(ValueError, "same non-zero number of runs"):
            g.summarize({"linked": [], "absent": []}, "ns_per_list_median")
        run = g.parse_bench(bench_text(10, 20))
        with self.assertRaisesRegex(ValueError, "same non-zero number of runs"):
            g.summarize({"linked": [run, run], "absent": [run]}, "ns_per_list_median")

    def test_summarize_names_missing_workload_in_later_linked_run(self) -> None:
        """Workload-set mismatches in later linked runs must be refused and named like absent runs."""
        full = g.parse_bench(bench_text(100, 200))
        partial = {name: fields for name, fields in full.items() if name != "prims"}
        with self.assertRaisesRegex(ValueError, "linked run 2"):
            g.summarize({"linked": [full, partial], "absent": [full, full]}, "ns_per_list_median")

    def test_summarize_refuses_pixel_drift_in_later_run(self) -> None:
        """Framebuffer hashes must be checked across every run, not only the first pair."""
        a = g.parse_bench(bench_text(100, 200, fb="1234"))
        b = g.parse_bench(bench_text(100, 200, fb="5678"))
        with self.assertRaisesRegex(ValueError, "different pixels"):
            g.summarize({"linked": [a, a], "absent": [a, b]}, "ns_per_list_median")

    def test_summarize_reports_metadata_medians_and_omits_missing_class_check(self) -> None:
        """Summary lines must show prims, fb_hash, and true linked/absent medians, and skip absent class_check."""
        linked_run = g.parse_bench(bench_text(150, 200, fb="1234", check=False))
        absent_run = g.parse_bench(bench_text(100, 200, fb="1234", check=False))
        report = g.summarize(
            {"linked": [linked_run, linked_run], "absent": [absent_run, absent_run]},
            "ns_per_list_median",
        )
        scene = next(line for line in report if line.startswith("scene:"))
        self.assertIn("prims=0", scene)
        self.assertIn("fb_hash=1234", scene)
        self.assertIn("ns_per_list_median linked=150 absent=100", scene)
        self.assertIn("over 2 pairs", scene)
        self.assertFalse(any(line.startswith("class_check:") for line in report))


class CliAndRunnerTests(unittest.TestCase):
    def test_run_bench_invokes_resolved_binary_with_bench_flag_and_checks_exit(self) -> None:
        """run_bench must pass '--bench <rounds>' and check=True so a crashing harness fails fast."""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "bench"
            fake_proc = subprocess.CompletedProcess(
                args=[], returncode=0, stdout=bench_text(10, 20), stderr=""
            )
            with mock.patch.object(g.subprocess, "run", return_value=fake_proc) as run_mock:
                parsed = g.run_bench(exe, 7)
            self.assertEqual(parsed["scene"]["ns_per_list_median"], "10")
            run_mock.assert_called_once_with(
                [str(exe.resolve()), "--bench", "7"],
                capture_output=True,
                text=True,
                check=True,
            )

    def test_main_rejects_invalid_rounds_and_pairs(self) -> None:
        """main must reject --rounds < 1 and --pairs < 2 because they cannot form a valid paired run."""
        with tempfile.TemporaryDirectory() as tmp:
            for bad_args in (["--dir", tmp, "--rounds", "0"], ["--dir", tmp, "--pairs", "1"]):
                err = io.StringIO()
                with contextlib.redirect_stderr(err), self.assertRaises(SystemExit) as cm:
                    g.main(bad_args)
                self.assertNotEqual(cm.exception.code, 0)

    def test_main_rejects_wrong_flight_symbols_in_either_flavour(self) -> None:
        """main must return 1 when linked ge.o lacks sr_flight_ symbols or absent ge.o still has them."""
        cases = (
            ("linked", ["T ge_run_list\n", "T ge_run_list\n"]),
            ("absent", ["         U sr_flight_record\n", "         U sr_flight_record\n"]),
        )
        with tempfile.TemporaryDirectory() as tmp:
            for expected_flavour, nm_outputs in cases:
                procs = [
                    subprocess.CompletedProcess(args=[], returncode=0, stdout=out, stderr="")
                    for out in nm_outputs
                ]
                out_buf, err_buf = io.StringIO(), io.StringIO()
                with (
                    mock.patch.object(g.subprocess, "run", side_effect=procs),
                    contextlib.redirect_stdout(out_buf),
                    contextlib.redirect_stderr(err_buf),
                ):
                    rc = g.main(["--dir", tmp, "--pairs", "2"])
                self.assertEqual(rc, 1)
                self.assertIn(f"ge.o ({expected_flavour})", err_buf.getvalue())

    def test_main_alternates_pairs_falls_back_from_exe_and_forwards_key(self) -> None:
        """main must alternate pair order, fall back to 'bench' when 'bench.exe' is absent, and forward --key."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for flavour in ("linked", "absent"):
                (root / flavour).mkdir()
                (root / flavour / "bench").write_text("", encoding="utf-8")

            nm_procs = [
                subprocess.CompletedProcess(
                    args=[], returncode=0, stdout="         U sr_flight_record\n", stderr=""
                ),
                subprocess.CompletedProcess(
                    args=[], returncode=0, stdout="T ge_run_list\n", stderr=""
                ),
            ]
            calls: list[tuple[str, str, int]] = []

            def fake_run_bench(exe: Path, rounds: int) -> dict[str, dict[str, str]]:
                calls.append((exe.parent.name, exe.name, rounds))
                parsed: dict[str, dict[str, str]] = g.parse_bench(bench_text(100, 200))
                return parsed

            out_buf, err_buf = io.StringIO(), io.StringIO()
            with (
                mock.patch.object(g.subprocess, "run", side_effect=nm_procs),
                mock.patch.object(g, "run_bench", side_effect=fake_run_bench),
                contextlib.redirect_stdout(out_buf),
                contextlib.redirect_stderr(err_buf),
            ):
                rc = g.main(
                    ["--dir", tmp, "--pairs", "3", "--rounds", "4", "--key", "ns_per_list_min"]
                )
            self.assertEqual(rc, 0)
            self.assertEqual(
                calls,
                [
                    ("linked", "bench", 4),
                    ("absent", "bench", 4),
                    ("absent", "bench", 4),
                    ("linked", "bench", 4),
                    ("linked", "bench", 4),
                    ("absent", "bench", 4),
                ],
            )
            self.assertIn("ns_per_list_min", out_buf.getvalue())

    def test_main_returns_nonzero_when_summarize_rejects_runs(self) -> None:
        """main must report summarize ValueErrors on stderr and return 1 instead of crashing or returning 0."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for flavour in ("linked", "absent"):
                (root / flavour).mkdir()
                (root / flavour / "bench").write_text("", encoding="utf-8")

            nm_procs = [
                subprocess.CompletedProcess(
                    args=[], returncode=0, stdout="         U sr_flight_record\n", stderr=""
                ),
                subprocess.CompletedProcess(
                    args=[], returncode=0, stdout="T ge_run_list\n", stderr=""
                ),
            ]

            def fake_run_bench(exe: Path, _rounds: int) -> dict[str, dict[str, str]]:
                fb = "aa" if exe.parent.name == "linked" else "bb"
                parsed: dict[str, dict[str, str]] = g.parse_bench(bench_text(100, 200, fb=fb))
                return parsed

            out_buf, err_buf = io.StringIO(), io.StringIO()
            with (
                mock.patch.object(g.subprocess, "run", side_effect=nm_procs),
                mock.patch.object(g, "run_bench", side_effect=fake_run_bench),
                contextlib.redirect_stdout(out_buf),
                contextlib.redirect_stderr(err_buf),
            ):
                rc = g.main(["--dir", tmp, "--pairs", "2"])
            self.assertEqual(rc, 1)
            self.assertIn("different pixels", err_buf.getvalue())


if __name__ == "__main__":
    unittest.main()
