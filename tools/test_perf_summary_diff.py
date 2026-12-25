#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from __future__ import annotations

import contextlib
import copy
import csv
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any

try:
    import perf_summary_diff
except ModuleNotFoundError:
    from tools import perf_summary_diff
try:
    import scratch_dir
except ModuleNotFoundError:
    from tools import scratch_dir

ROOT = Path(__file__).resolve().parent.parent


def summary() -> dict:
    return {
        "schema": "nakagawa-perf-v1",
        "build": {"aot_instruction_hook": False},
        "wall_ns": 100,
        "interval_count": 1,
        "vblanks": {"count": 1, "presents": 1, "present_skips": 0},
        "guest": {
            "ns": 10,
            "idle_ns": 0,
            "aot_ns": 6,
            "aot_calls": 2,
            "aot_instruction_count": None,
            "interpreter_ns": 4,
            "interpreter_calls": 1,
            "interpreter_instructions": 3,
        },
        "transitions": {
            "aot_to_interpreter_count": 1,
            "interpreter_to_aot_count": 1,
            "top_pcs": {
                "aot_to_interpreter": [{"pc": "0x1000", "reason": "dispatch-miss", "count": 1}],
                "interpreter_to_aot": [{"pc": "0x2000", "reason": "aot-handoff", "count": 1}],
            },
        },
        "scheduler": {
            "running_ns": 8,
            "runnable_ns": 1,
            "blocked_ns": 0,
            "idle_ns": 1,
            "context_switches": 1,
            "blocked_transitions": 0,
            "wake_transitions": 0,
        },
        "vfpu": {
            "ns": 0,
            "count": 0,
            "interpreter_count": 0,
            "aot_instruction_count": 0,
            "interpreter_ns": 0,
            "aot_ns": 0,
            "errors": 0,
            "families": {"load": 0, "store": 0, "arithmetic": 0, "prefix": 0, "other": 0},
        },
        "ge": {"cpu_ns": 0, "cpu_calls": 0, "transform_sample_ns": 0, "primitive_ns": 0,
               "submits": 0, "waits": 0, "wait_ns": 0, "present_submits": 0,
               "present_waits": 0, "present_wait_ns": 0},
        "vulkan": {"submit_ns": 0, "submits": 0, "wait_ns": 0, "waits": 0,
                    "readback_ns": 0, "readbacks": 0, "readback_bytes": 0,
                    "pipeline_creation_ns": 0, "pipeline_creations": 0},
        "textures": {"decode_ns": 0, "decodes": 0, "decoded_bytes": 0,
                      "cache_hits": 0, "cache_misses": 0},
        "storage": {"iso_read_ns": 0, "iso_reads": 0, "iso_read_bytes": 0,
                     "iso_failures": 0, "vfs_read_ns": 0, "vfs_reads": 0,
                     "vfs_read_bytes": 0, "vfs_failures": 0},
        "media": {"h264_decode_ns": 0, "h264_decodes": 0, "h264_failures": 0,
                   "atrac_decode_ns": 0, "atrac_decodes": 0, "atrac_failures": 0},
        "audio": {"mix_ns": 0, "mix_calls": 0, "output_ns": 0, "output_calls": 0,
                   "output_frames": 0},
        "boundaries": [],
    }


class PerfSummaryDiffTests(unittest.TestCase):
    def test_diff_ignores_wall_and_interval_but_reports_metrics(self):
        before = summary()
        after = copy.deepcopy(before)
        after["wall_ns"] = 999999
        after["interval_count"] = 8
        after["guest"]["aot_ns"] = 7
        result = perf_summary_diff.diff_summaries(before, after)
        self.assertTrue(result["changed"])
        paths = {change["path"] for change in result["changes"]}
        self.assertNotIn("$.wall_ns", paths)
        self.assertNotIn("$.interval_count", paths)
        self.assertIn("$.guest.aot_ns", paths)

    def test_null_is_not_zero(self):
        before = summary()
        after = copy.deepcopy(before)
        after["guest"]["aot_instruction_count"] = 0
        result = perf_summary_diff.diff_summaries(before, after)
        self.assertTrue(result["changed"])
        self.assertIn("$.guest.aot_instruction_count", {change["path"] for change in result["changes"]})

    def test_transition_order_is_not_a_difference(self):
        before = summary()
        before["transitions"]["top_pcs"]["aot_to_interpreter"].append({
            "pc": "0x3000", "reason": "stale-block", "count": 1,
        })
        after = copy.deepcopy(before)
        after["transitions"]["top_pcs"]["aot_to_interpreter"].reverse()
        result = perf_summary_diff.diff_summaries(before, after)
        self.assertFalse(any(change["path"].startswith("$.transitions.top_pcs") for change in result["changes"]))

    def test_ranking_keeps_overlapping_metrics_separate(self):
        value = summary()
        value["guest"]["aot_ns"] = 0
        value["guest"]["interpreter_ns"] = 0
        value["scheduler"]["runnable_ns"] = 0
        value["scheduler"]["idle_ns"] = 0
        value["vulkan"]["wait_ns"] = 12
        value["vulkan"]["readback_ns"] = 8
        value["storage"]["vfs_read_ns"] = 4
        ranking = perf_summary_diff.diff_summaries(value, value)["ranking"]
        self.assertEqual([item["metric"] for item in ranking],
                         ["vulkan.wait_ns", "vulkan.readback_ns", "storage.vfs_read_ns"])

    def test_ge_frontend_estimates_are_ranked_and_old_summaries_remain_valid(self):
        value = summary()
        stages = {
            "command_dispatch": {"estimated_ns": 12},
            "draw_setup": {"estimated_ns": 7},
            "vertex_fetch_decode": {"estimated_ns": 0},
            "transform": {"estimated_ns": 31},
            "lighting": {"estimated_ns": 0},
            "clipping_acceptance": {"estimated_ns": 4},
            "assembly": {"estimated_ns": 0},
        }
        value["ge"]["frontend_profile"] = {"stages": stages}
        ranking = perf_summary_diff.diff_summaries(value, value)["ranking"]
        self.assertEqual(
            [item["metric"] for item in ranking
             if item["metric"].startswith("ge.frontend_profile.")],
            ["ge.frontend_profile.stages.transform.estimated_ns",
             "ge.frontend_profile.stages.command_dispatch.estimated_ns",
             "ge.frontend_profile.stages.draw_setup.estimated_ns",
             "ge.frontend_profile.stages.clipping_acceptance.estimated_ns"],
        )
        old_ranking = perf_summary_diff.diff_summaries(summary(), summary())["ranking"]
        self.assertFalse(any(item["metric"].startswith("ge.frontend_profile.")
                             for item in old_ranking))

    def test_rejects_nonfinite_tolerance(self):
        before = summary()
        after = copy.deepcopy(before)
        after["guest"]["aot_ns"] += 1
        for tolerance in (float("inf"), float("nan")):
            with self.subTest(tolerance=tolerance):
                with self.assertRaisesRegex(perf_summary_diff.PerfSummaryError, "finite"):
                    perf_summary_diff.diff_summaries(before, after, tolerance)

    def test_rejects_nonfinite_metric(self):
        for metric, value in (("guest.aot_ns", float("nan")),
                              ("vulkan.wait_ns", float("inf"))):
            with self.subTest(metric=metric, value=value), tempfile.TemporaryDirectory() as temp:
                candidate = summary()
                group, field = metric.split(".")
                candidate[group][field] = value
                path = Path(temp) / "summary.json"
                path.write_text(json.dumps(candidate), encoding="utf-8")
                with self.assertRaisesRegex(perf_summary_diff.PerfSummaryError, "finite"):
                    perf_summary_diff.load_summary(path)

    def test_tolerance_handling_with_large_integers(self):
        before = summary()
        after = copy.deepcopy(before)
        before["guest"]["aot_ns"] = 10**20
        after["guest"]["aot_ns"] = 10**20 + 1000

        result = perf_summary_diff.diff_summaries(before, after, tolerance=1e-18)

        changed_paths = {change["path"] for change in result["changes"]}
        self.assertIn("$.guest.aot_ns", changed_paths)

    def test_tolerance_boundary_uses_the_decimal_value_typed(self):
        # 0.3 is not exact in binary. A change of exactly 30% of 10 is within --tolerance 0.3.
        for after_value in (13, 7):
            with self.subTest(after=after_value):
                before = summary()
                after = copy.deepcopy(before)
                before["guest"]["aot_ns"] = 10
                after["guest"]["aot_ns"] = after_value
                result = perf_summary_diff.diff_summaries(before, after, tolerance=0.3)
                self.assertNotIn("$.guest.aot_ns", {change["path"] for change in result["changes"]})

    def test_tolerance_handles_integers_beyond_float_range(self):
        before = summary()
        after = copy.deepcopy(before)
        before["guest"]["aot_ns"] = 10**400
        after["guest"]["aot_ns"] = 10**400 + 1
        close = perf_summary_diff.diff_summaries(before, after, tolerance=1e-18)
        self.assertNotIn("$.guest.aot_ns", {change["path"] for change in close["changes"]})
        after["guest"]["aot_ns"] = 10**400 + 10**390
        far = perf_summary_diff.diff_summaries(before, after, tolerance=1e-18)
        self.assertIn("$.guest.aot_ns", {change["path"] for change in far["changes"]})

    def test_zero_tolerance_preserves_adjacent_large_integer_differences(self):
        before = summary()
        after = copy.deepcopy(before)
        before["guest"]["aot_ns"] = 1 << 53
        after["guest"]["aot_ns"] = (1 << 53) + 1
        before["transitions"]["aot_to_interpreter_count"] = 1 << 53
        after["transitions"]["aot_to_interpreter_count"] = (1 << 53) + 1

        result = perf_summary_diff.diff_summaries(before, after)

        changed_paths = {change["path"] for change in result["changes"]}
        self.assertIn("$.guest.aot_ns", changed_paths)
        self.assertIn("$.transitions.aot_to_interpreter_count", changed_paths)

    def test_runtime_transition_summary_and_disabled_path(self):
        compiler = shutil.which("gcc")
        if compiler is None:
            self.skipTest("TOOLCHAIN_MISSING: gcc is not available")
        with scratch_dir.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "perf_harness.c"
            executable = root / ("perf_harness.exe" if os.name == "nt" else "perf_harness")
            source.write_text(
                "#include \"perf.h\"\n"
                "int main(void) {\n"
                "    sr_perf_init();\n"
                "    sr_perf_guest_begin();\n"
                "    sr_perf_aot_begin(0x1000u);\n"
                "    sr_perf_interp_begin(0x2000u);\n"
                "    sr_perf_interp_instruction();\n"
                "    sr_perf_aot_begin(0x3000u);\n"
                "    sr_perf_aot_instruction(0x3000u, 0u);\n"
                "    sr_perf_aot_end();\n"
                "    sr_perf_interp_end(0x3000u, 1);\n"
                "    sr_perf_aot_end();\n"
                "    sr_perf_guest_end();\n"
                "    sr_perf_shutdown();\n"
                "    return 0;\n"
                "}\n",
                encoding="ascii",
            )
            compile_result = subprocess.run(
                [compiler, "-std=c11", "-I", str(ROOT / "src" / "rt"),
                 str(source), str(ROOT / "src" / "rt" / "perf.c"), "-o", str(executable)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            enabled_json = root / "enabled.json"
            enabled_csv = root / "enabled.csv"
            enabled_env = os.environ.copy()
            enabled_env.update({"SR_PERF": "1", "SR_PERF_JSON": str(enabled_json),
                                "SR_PERF_CSV": str(enabled_csv)})
            enabled = subprocess.run([str(executable)], env=enabled_env,
                                     capture_output=True, text=True, check=False)
            self.assertEqual(enabled.returncode, 0, enabled.stderr)
            value = json.loads(enabled_json.read_text(encoding="utf-8"))
            self.assertEqual(value["transitions"]["aot_to_interpreter_count"], 1)
            self.assertEqual(value["transitions"]["interpreter_to_aot_count"], 1)
            self.assertEqual(value["transitions"]["top_pcs"]["aot_to_interpreter"][0]["pc"], "0x00002000")
            self.assertEqual(value["transitions"]["top_pcs"]["interpreter_to_aot"][0]["pc"], "0x00003000")
            self.assertEqual(value["guest"]["interpreter_instructions"], 1)
            with enabled_csv.open(newline="", encoding="utf-8") as handle:
                rows = list(csv.reader(handle))
            self.assertGreaterEqual(len(rows), 2)
            self.assertTrue(rows[0])
            for row in rows[1:]:
                self.assertEqual(len(rows[0]), len(row))
            disabled_json = root / "disabled.json"
            disabled_csv = root / "disabled.csv"
            disabled_env = os.environ.copy()
            disabled_env.update({"SR_PERF": "0", "SR_PERF_JSON": str(disabled_json),
                                 "SR_PERF_CSV": str(disabled_csv)})
            disabled = subprocess.run([str(executable)], env=disabled_env,
                                      capture_output=True, text=True, check=False)
            self.assertEqual(disabled.returncode, 0, disabled.stderr)
            self.assertFalse(disabled_json.exists())
            self.assertFalse(disabled_csv.exists())

        value = summary()
        value["schema"] = "other"
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "bad.json"
            path.write_text(json.dumps(value), encoding="utf-8")
            result = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "perf_summary_diff.py"), str(path), str(path)],
                capture_output=True,
                text=True,
                check=False,
            )
        self.assertEqual(result.returncode, 2)
        self.assertIn("expected 'nakagawa-perf-v1'", result.stderr)

    def _assert_invalid(self, value: Any, fragment: str) -> None:
        with self.assertRaises(perf_summary_diff.PerfSummaryError) as caught:
            perf_summary_diff.validate_summary(value)
        self.assertIn(fragment, str(caught.exception))

    def _paths(self, before: dict, after: dict, tolerance: float = 0.0) -> list[str]:
        result = perf_summary_diff.diff_summaries(before, after, tolerance)
        return [change["path"] for change in result["changes"]]

    def _write_summaries(self, root: str, *values: Any) -> list[str]:
        paths = []
        for index, value in enumerate(values):
            path = Path(root) / f"summary{index}.json"
            path.write_text(json.dumps(value), encoding="utf-8")
            paths.append(str(path))
        return paths

    def _run_main(self, argv: list[str]) -> tuple[int, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = perf_summary_diff.main(argv)
        return code, out.getvalue(), err.getvalue()

    def test_validation_rejects_a_wrong_schema_and_a_non_object_root(self):
        """A file that is not an SR_PERF v1 summary must be refused, not diffed as if it were one."""
        self._assert_invalid([], "$: expected an object")
        wrong = summary()
        wrong["schema"] = "nakagawa-perf-v2"
        self._assert_invalid(wrong, "$.schema")
        del wrong["schema"]
        self._assert_invalid(wrong, "$.schema")

    def test_validation_requires_every_top_level_property(self):
        """A truncated summary must name the missing section instead of comparing as 'unchanged'."""
        for key in ("schema", "build", "wall_ns", "interval_count", "vblanks", "guest", "transitions",
                    "scheduler", "vfpu", "ge", "vulkan", "textures", "storage", "media", "audio",
                    "boundaries"):
            with self.subTest(key=key):
                value = summary()
                del value[key]
                self._assert_invalid(value, f"$.{key}")

    def test_validation_requires_object_sections_and_an_array_of_boundaries(self):
        """Each metric section must be an object, so a scalar or list cannot stand in for it."""
        for key in ("build", "vblanks", "guest", "transitions", "scheduler", "vfpu", "ge", "vulkan",
                    "textures", "storage", "media", "audio"):
            with self.subTest(key=key):
                value = summary()
                value[key] = []
                self._assert_invalid(value, f"$.{key}: expected an object")
        value = summary()
        value["boundaries"] = {}
        self._assert_invalid(value, "$.boundaries: expected an array")

    def test_validation_wall_and_interval_must_be_non_negative_integers(self):
        """Run totals are counts: a bool, a float or a negative number is a corrupt summary."""
        for key in ("wall_ns", "interval_count"):
            for bad in (True, -1, 1.5, "7", None):
                with self.subTest(key=key, bad=bad):
                    value = summary()
                    value[key] = bad
                    self._assert_invalid(value, f"$.{key}: expected a non-negative integer")

    def test_validation_guest_requires_its_counters_and_checks_the_instruction_census(self):
        """The guest counters feed the ranking; a missing one, or a bad census count, must be refused."""
        for key in ("ns", "aot_ns", "aot_calls", "aot_instruction_count", "interpreter_ns",
                    "interpreter_calls", "interpreter_instructions"):
            with self.subTest(missing=key):
                value = summary()
                del value["guest"][key]
                self._assert_invalid(value, f"$.guest.{key}")
        for bad in (-1, True, 1.5, "7"):
            with self.subTest(census=bad):
                value = summary()
                value["guest"]["aot_instruction_count"] = bad
                self._assert_invalid(value, "$.guest.aot_instruction_count")
        value = summary()
        value["guest"]["aot_instruction_count"] = 12
        perf_summary_diff.validate_summary(value)

    REQUIRED_RANKING = (
        "guest.aot_ns", "guest.interpreter_ns", "vfpu.ns", "scheduler.runnable_ns",
        "scheduler.blocked_ns", "scheduler.idle_ns", "ge.cpu_ns", "vulkan.submit_ns",
        "vulkan.wait_ns", "vulkan.readback_ns", "vulkan.pipeline_creation_ns", "textures.decode_ns",
        "storage.iso_read_ns", "storage.vfs_read_ns", "media.h264_decode_ns",
        "media.atrac_decode_ns", "audio.mix_ns", "audio.output_ns",
    )
    OPTIONAL_RANKING = tuple(
        f"ge.frontend_profile.stages.{stage}.estimated_ns"
        for stage in ("command_dispatch", "draw_setup", "vertex_fetch_decode", "transform",
                      "lighting", "clipping_acceptance", "assembly"))

    @staticmethod
    def _set_path(value: dict, path: str, new: Any) -> None:
        parts = path.split(".")
        node = value
        for part in parts[:-1]:
            node = node.setdefault(part, {})
        node[parts[-1]] = new

    def test_validation_requires_each_required_ranking_metric_to_be_a_valid_number(self):
        """A summary missing a ranked time, or holding a bool, a negative or a string there, is refused."""
        for path in self.REQUIRED_RANKING:
            group, field = path.split(".")
            with self.subTest(path=path, case="missing"):
                value = summary()
                del value[group][field]
                self._assert_invalid(value, f"$.{path}")
            for bad in (True, -1, "7", None):
                with self.subTest(path=path, bad=bad):
                    value = summary()
                    value[group][field] = bad
                    self._assert_invalid(value, f"$.{path}: expected a finite non-negative number")

    def test_validation_optional_frontend_estimates_may_be_absent_but_not_invalid(self):
        """Old summaries lack the frontend estimates; a present one must still be a sane number."""
        for path in self.OPTIONAL_RANKING:
            perf_summary_diff.validate_summary(summary())
            for bad in (-1, True, "7"):
                with self.subTest(path=path, bad=bad):
                    value = summary()
                    self._set_path(value, path, bad)
                    self._assert_invalid(value, f"$.{path}")

    def test_validation_transition_sections_are_required(self):
        """The transition counters and both top-PC lists must exist for the diff to compare them."""
        for key in ("aot_to_interpreter_count", "interpreter_to_aot_count", "top_pcs"):
            with self.subTest(missing=key):
                value = summary()
                del value["transitions"][key]
                self._assert_invalid(value, f"$.transitions.{key}")
        value = summary()
        value["transitions"]["top_pcs"] = []
        self._assert_invalid(value, "$.transitions.top_pcs: expected an object")
        for direction in ("aot_to_interpreter", "interpreter_to_aot"):
            with self.subTest(missing=direction):
                value = summary()
                del value["transitions"]["top_pcs"][direction]
                self._assert_invalid(value, f"$.transitions.top_pcs.{direction}")

    def test_validation_top_pc_lists_hold_at_most_sixteen_entries(self):
        """The runtime keeps 16 top PCs; 17 means a corrupt summary, and 16 must still be accepted."""
        for direction in ("aot_to_interpreter", "interpreter_to_aot"):
            with self.subTest(direction=direction):
                value = summary()
                entries = [{"pc": f"0x{0x1000 + index:x}", "reason": "r", "count": 1}
                           for index in range(16)]
                value["transitions"]["top_pcs"][direction] = entries
                perf_summary_diff.validate_summary(value)
                entries.append({"pc": "0x9000", "reason": "r", "count": 1})
                self._assert_invalid(value, f"$.transitions.top_pcs.{direction}")
                value["transitions"]["top_pcs"][direction] = {}
                self._assert_invalid(value, f"$.transitions.top_pcs.{direction}")

    def test_validation_top_pc_entries_need_a_hex_pc_a_reason_and_a_count(self):
        """A malformed entry would be keyed wrongly in the diff, so each field is checked."""
        def with_entry(entry: Any) -> dict:
            value = summary()
            value["transitions"]["top_pcs"]["aot_to_interpreter"] = [entry]
            return value

        good = {"pc": "0xABCDef09", "reason": "dispatch-miss", "count": 3}
        perf_summary_diff.validate_summary(with_entry(good))
        self._assert_invalid(with_entry(5), "[0]: expected an object")
        for key in ("pc", "reason", "count"):
            entry = dict(good)
            del entry[key]
            with self.subTest(missing=key):
                self._assert_invalid(with_entry(entry), f"[0].{key}")
        for bad in (5, None, "0x", "1000", "0xZZ", "0x10G", "0x 10"):
            with self.subTest(pc=bad):
                self._assert_invalid(with_entry({**good, "pc": bad}), "[0].pc: expected a hexadecimal string")
        for bad in (5, None, ""):
            with self.subTest(reason=bad):
                self._assert_invalid(with_entry({**good, "reason": bad}), "[0].reason: expected a non-empty string")
        for bad in (-1, 1.5, True, "3", None):
            with self.subTest(count=bad):
                self._assert_invalid(with_entry({**good, "count": bad}), "[0].count")

    def test_validation_refuses_duplicate_pc_reason_pairs_but_allows_distinct_reasons(self):
        """The diff keys entries by (pc, reason); a duplicate would silently drop one count."""
        value = summary()
        first = {"pc": "0x1000", "reason": "dispatch-miss", "count": 1}
        value["transitions"]["top_pcs"]["aot_to_interpreter"] = [first, dict(first, count=9)]
        self._assert_invalid(value, "[1]: duplicate PC/reason")
        value["transitions"]["top_pcs"]["aot_to_interpreter"] = [first, dict(first, reason="stale-block")]
        perf_summary_diff.validate_summary(value)
        value["transitions"]["top_pcs"]["aot_to_interpreter"] = [first]
        value["transitions"]["top_pcs"]["interpreter_to_aot"] = [first]
        perf_summary_diff.validate_summary(value)

    def test_load_summary_reports_unreadable_and_malformed_json_as_summary_errors(self):
        """Callers catch PerfSummaryError only; an OS or JSON error must be translated, not leaked."""
        with tempfile.TemporaryDirectory() as temp:
            missing = Path(temp) / "absent.json"
            with self.assertRaisesRegex(perf_summary_diff.PerfSummaryError, "cannot read JSON"):
                perf_summary_diff.load_summary(missing)
            broken = Path(temp) / "broken.json"
            broken.write_text("{not json", encoding="utf-8")
            with self.assertRaisesRegex(perf_summary_diff.PerfSummaryError, "cannot read JSON"):
                perf_summary_diff.load_summary(broken)
            good = Path(temp) / "good.json"
            good.write_text(json.dumps(summary()), encoding="utf-8")
            self.assertEqual(perf_summary_diff.load_summary(good), summary())

    def test_identical_summaries_report_no_change_and_the_diff_envelope(self):
        """Exit status and CI gates read 'changed'; equal values (null included) must not count as changes."""
        before = summary()
        result = perf_summary_diff.diff_summaries(before, copy.deepcopy(before), tolerance=0.25)
        self.assertEqual(result["schema"], "nakagawa-perf-diff-v1")
        self.assertIs(result["changed"], False)
        self.assertEqual(result["changes"], [])
        self.assertEqual(result["tolerance"], 0.25)
        self.assertEqual(perf_summary_diff.diff_summaries(before, before)["tolerance"], 0.0)

    def test_change_records_carry_before_after_and_a_signed_delta_for_numbers_only(self):
        """A reader needs the direction of a regression (after - before) and no delta for non-numbers."""
        before = summary()
        after = copy.deepcopy(before)
        after["guest"]["aot_ns"] = 4
        after["guest"]["aot_instruction_count"] = 0
        after["build"]["aot_instruction_hook"] = True
        result = perf_summary_diff.diff_summaries(before, after)
        self.assertTrue(result["changed"])
        self.assertEqual(result["changes"], [
            {"path": "$.build.aot_instruction_hook", "before": False, "after": True},
            {"path": "$.guest.aot_instruction_count", "before": None, "after": 0},
            {"path": "$.guest.aot_ns", "before": 6, "after": 4, "delta": -2},
        ])

    def test_changes_are_reported_in_sorted_path_order(self):
        """The report is diffed by humans and tools, so its order must not depend on hash order."""
        before = summary()
        after = copy.deepcopy(before)
        after["vulkan"]["wait_ns"] = 1
        after["audio"]["mix_ns"] = 1
        after["storage"]["vfs_reads"] = 1
        after["guest"]["ns"] = 11
        after["guest"]["aot_ns"] = 7
        after["media"]["h264_decodes"] = 1
        after["textures"]["cache_hits"] = 1
        after["scheduler"]["running_ns"] = 9
        self.assertEqual(self._paths(before, after), [
            "$.audio.mix_ns", "$.guest.aot_ns", "$.guest.ns", "$.media.h264_decodes",
            "$.scheduler.running_ns", "$.storage.vfs_reads", "$.textures.cache_hits",
            "$.vulkan.wait_ns"])

    def test_added_and_removed_properties_are_changes(self):
        """A metric appearing or disappearing between runs is a schema drift the diff must show."""
        before = summary()
        after = copy.deepcopy(before)
        after["guest"]["new_counter"] = 5
        del after["guest"]["idle_ns"]
        result = perf_summary_diff.diff_summaries(before, after)
        self.assertEqual(result["changes"], [
            {"path": "$.guest.idle_ns", "before": 0, "after": None},
            {"path": "$.guest.new_counter", "before": None, "after": 5},
        ])

    def test_list_length_and_element_changes_are_reported(self):
        """Boundary notes are a list: a different count or a changed element must show up."""
        before = summary()
        before["boundaries"] = [{"metric": "aot_vfpu_time", "status": "partial"}]
        after = copy.deepcopy(before)
        after["boundaries"][0]["status"] = "sampled"
        self.assertEqual(self._paths(before, after), ["$.boundaries[0].status"])
        after["boundaries"].append({"metric": "extra", "status": "partial"})
        result = perf_summary_diff.diff_summaries(before, after)
        self.assertIn({"path": "$.boundaries.length", "before": 1, "after": 2, "delta": 1},
                      result["changes"])
        self.assertIn("$.boundaries[0].status", {change["path"] for change in result["changes"]})

    def test_tolerance_is_relative_to_the_baseline_with_a_floor_of_one(self):
        """Near-zero baselines would otherwise make any change infinite; and a drop is as big as a rise."""
        for after_value, expect_change in ((1, False), (2, True)):
            with self.subTest(after=after_value):
                before = summary()
                after = copy.deepcopy(before)
                before["guest"]["aot_ns"] = 0
                after["guest"]["aot_ns"] = after_value
                self.assertEqual("$.guest.aot_ns" in self._paths(before, after, 1.0), expect_change)
        before = summary()
        after = copy.deepcopy(before)
        before["guest"]["aot_ns"] = 10
        after["guest"]["aot_ns"] = 1
        self.assertIn("$.guest.aot_ns", self._paths(before, after, 0.3))

    def test_tolerance_must_be_a_finite_non_negative_number(self):
        """A negative or boolean tolerance is a caller mistake and must not silently loosen the diff."""
        before = summary()
        for tolerance in (-0.5, -1e-9, True):
            with self.subTest(tolerance=tolerance):
                with self.assertRaisesRegex(perf_summary_diff.PerfSummaryError, "non-negative"):
                    perf_summary_diff.diff_summaries(before, before, tolerance)

    def test_diff_validates_both_summaries(self):
        """A diff against a corrupt baseline or candidate must fail, not report a misleading result."""
        good = summary()
        bad = summary()
        bad["schema"] = "other"
        with self.assertRaisesRegex(perf_summary_diff.PerfSummaryError, "schema"):
            perf_summary_diff.diff_summaries(bad, good)
        with self.assertRaisesRegex(perf_summary_diff.PerfSummaryError, "schema"):
            perf_summary_diff.diff_summaries(good, bad)

    def _transition_summary(self, forward: list, backward: list) -> dict:
        value = summary()
        value["transitions"]["top_pcs"]["aot_to_interpreter"] = forward
        value["transitions"]["top_pcs"]["interpreter_to_aot"] = backward
        return value

    def test_transition_changes_are_keyed_by_pc_and_reason_in_both_directions(self):
        """Top-PC counts are compared per (pc, reason); a moved, new or vanished PC is a change."""
        before = self._transition_summary(
            [{"pc": "0x1000", "reason": "dispatch-miss", "count": 10},
             {"pc": "0x1000", "reason": "stale-block", "count": 4}],
            [{"pc": "0x2000", "reason": "aot-handoff", "count": 10},
             {"pc": "0x2400", "reason": "aot-handoff", "count": 6}])
        after = self._transition_summary(
            [{"pc": "0x1000", "reason": "dispatch-miss", "count": 20},
             {"pc": "0x3000", "reason": "new-reason", "count": 2}],
            [{"pc": "0x2000", "reason": "aot-handoff", "count": 13},
             {"pc": "0x2400", "reason": "aot-handoff", "count": 60}])
        result = perf_summary_diff.diff_summaries(before, after, tolerance=0.3)
        self.assertEqual(result["changes"], [
            {"path": "$.transitions.top_pcs.aot_to_interpreter[0x1000:dispatch-miss]",
             "before": 10, "after": 20, "delta": 10},
            {"path": "$.transitions.top_pcs.aot_to_interpreter[0x1000:stale-block]",
             "before": 4, "after": None},
            {"path": "$.transitions.top_pcs.aot_to_interpreter[0x3000:new-reason]",
             "before": None, "after": 2},
            {"path": "$.transitions.top_pcs.interpreter_to_aot[0x2400:aot-handoff]",
             "before": 6, "after": 60, "delta": 54},
        ])

    def test_transition_changes_are_sorted_and_order_is_irrelevant_in_both_directions(self):
        """Reordering either top-PC list is no change, and reported changes follow sorted key order."""
        pcs = ["0x5000", "0x1000", "0x4000", "0x2000", "0x3000"]
        entries = [{"pc": pc, "reason": "r", "count": 1} for pc in pcs]
        before = self._transition_summary([], [])
        after = self._transition_summary(list(entries), list(entries))
        expected = [f"$.transitions.top_pcs.{direction}[{pc}:r]"
                    for direction in ("aot_to_interpreter", "interpreter_to_aot")
                    for pc in sorted(pcs)]
        self.assertEqual(self._paths(before, after), expected)
        shuffled = self._transition_summary(list(reversed(entries)), list(reversed(entries)))
        self.assertEqual(self._paths(after, shuffled), [])

    def test_ranking_orders_by_time_then_metric_name_and_uses_the_candidate(self):
        """The ranking names where time goes now: largest first, ties alphabetical, candidate values."""
        before = summary()
        after = copy.deepcopy(before)
        for path in ("guest.aot_ns", "guest.interpreter_ns", "scheduler.runnable_ns",
                     "scheduler.idle_ns"):
            group, field = path.split(".")
            after[group][field] = 0
        after["vulkan"]["wait_ns"] = 5
        after["audio"]["mix_ns"] = 5
        after["storage"]["iso_read_ns"] = 5
        after["textures"]["decode_ns"] = 9
        before["textures"]["decode_ns"] = 100
        ranking = perf_summary_diff.diff_summaries(before, after)["ranking"]
        self.assertEqual(ranking, [
            {"metric": "textures.decode_ns", "ns": 9},
            {"metric": "audio.mix_ns", "ns": 5},
            {"metric": "storage.iso_read_ns", "ns": 5},
            {"metric": "vulkan.wait_ns", "ns": 5},
        ])

    def test_ranking_covers_every_time_metric(self):
        """Each ranked time metric must appear when non-zero, or a hot spot would go unreported."""
        value = summary()
        paths = self.REQUIRED_RANKING + self.OPTIONAL_RANKING
        for index, path in enumerate(paths):
            self._set_path(value, path, 1000 + index)
        ranking = perf_summary_diff.diff_summaries(value, value)["ranking"]
        self.assertEqual({item["metric"] for item in ranking}, set(paths))
        self.assertEqual(len(ranking), len(paths))
        self.assertEqual([item["ns"] for item in ranking], sorted((item["ns"] for item in ranking), reverse=True))

    def test_main_prints_json_and_exits_zero_when_nothing_changed(self):
        """CI scripts rely on exit 0 plus a parseable report for an unchanged run."""
        with tempfile.TemporaryDirectory() as temp:
            baseline, candidate = self._write_summaries(temp, summary(), summary())
            code, out, err = self._run_main([baseline, candidate])
        self.assertEqual((code, err), (0, ""))
        report = json.loads(out)
        self.assertIs(report["changed"], False)
        self.assertEqual(report["schema"], "nakagawa-perf-diff-v1")

    def test_main_exits_one_for_a_change_with_baseline_first_and_sorted_output(self):
        """Exit 1 flags a regression; the first file is the baseline, and the text output is stable."""
        candidate_value = summary()
        candidate_value["guest"]["aot_ns"] = 7
        with tempfile.TemporaryDirectory() as temp:
            baseline, candidate = self._write_summaries(temp, summary(), candidate_value)
            code, out, err = self._run_main([baseline, candidate])
        self.assertEqual((code, err), (1, ""))
        report = json.loads(out)
        self.assertEqual(report["changes"], [
            {"path": "$.guest.aot_ns", "before": 6, "after": 7, "delta": 1}])
        self.assertEqual(report["tolerance"], 0.0)
        self.assertEqual(out, json.dumps(report, indent=2, sort_keys=True) + "\n")

    def test_main_tolerance_option_hides_small_changes(self):
        """--tolerance must reach the diff, and it defaults to exact comparison."""
        candidate_value = summary()
        candidate_value["guest"]["aot_ns"] = 7
        with tempfile.TemporaryDirectory() as temp:
            baseline, candidate = self._write_summaries(temp, summary(), candidate_value)
            self.assertEqual(self._run_main([baseline, candidate])[0], 1)
            code, out, _ = self._run_main([baseline, candidate, "--tolerance", "0.5"])
            self.assertEqual(code, 0)
            self.assertEqual(json.loads(out)["tolerance"], 0.5)
            self.assertEqual(self._run_main([baseline, candidate, "--tolerance", "0.1"])[0], 1)

    def test_main_reports_unusable_input_on_stderr_with_exit_two(self):
        """Bad input is exit 2 with 'error:' on stderr and nothing on stdout, apart from a changed diff (1)."""
        bad_value = summary()
        bad_value["schema"] = "other"
        with tempfile.TemporaryDirectory() as temp:
            good, bad = self._write_summaries(temp, summary(), bad_value)
            absent = str(Path(temp) / "absent.json")
            for argv in ([good, bad], [bad, good], [good, absent], [good, good, "--tolerance", "-1"],
                         [good, good, "--tolerance", "nan"]):
                with self.subTest(argv=argv[2:] or [Path(argv[1]).name]):
                    code, out, err = self._run_main(argv)
                    self.assertEqual(code, 2)
                    self.assertEqual(out, "")
                    self.assertTrue(err.startswith("error: "), err)

    def _run_aot_vfpu_harness(self, census: bool) -> dict:
        compiler = shutil.which("gcc")
        if compiler is None:
            self.skipTest("TOOLCHAIN_MISSING: gcc is not available")
        # 4096 straight-line vadd.s words (opcode 0x18) at consecutive PCs, then 4096 vdot.q
        # (opcode 0x19) words each followed by a jump-away PC, then 8192 scalar words.
        harness = (
            "#include \"perf.h\"\n"
            "int main(void) {\n"
            "    sr_perf_init();\n"
            "    sr_perf_guest_begin();\n"
            "    sr_perf_aot_begin(0x1000u);\n"
            "    uint32_t pc = 0x1000u;\n"
            "    for (unsigned i = 0; i < 4096u; i++, pc += 4u) sr_perf_aot_instruction(pc, 0x60000000u);\n"
            "    for (unsigned i = 0; i < 4096u; i++) {\n"
            "        sr_perf_aot_instruction(0x20000u + i * 16u, 0x64008080u);\n"
            "        sr_perf_aot_instruction(0x40000u + i * 16u, 0x00000000u);\n"
            "    }\n"
            "    pc = 0x80000u;\n"
            "    for (unsigned i = 0; i < 8192u; i++, pc += 4u) sr_perf_aot_instruction(pc, 0x24020001u);\n"
            "    sr_perf_aot_end();\n"
            "    sr_perf_guest_end();\n"
            "    sr_perf_shutdown();\n"
            "    return 0;\n"
            "}\n"
        )
        with scratch_dir.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "aot_vfpu_harness.c"
            executable = root / ("aot_vfpu_harness.exe" if os.name == "nt" else "aot_vfpu_harness")
            source.write_text(harness, encoding="ascii")
            flags = ["-DPERF_AOT_INSTRUCTIONS=1"] if census else []
            built = subprocess.run(
                [compiler, "-std=c11", *flags, "-I", str(ROOT / "src" / "rt"), str(source),
                 str(ROOT / "src" / "rt" / "perf.c"), "-o", str(executable)],
                capture_output=True, text=True, check=False)
            self.assertEqual(built.returncode, 0, built.stderr)
            out = root / "summary.json"
            env = os.environ.copy()
            env.update({"SR_PERF": "1", "SR_PERF_JSON": str(out)})
            env.pop("SR_PERF_CSV", None)
            ran = subprocess.run([str(executable)], env=env, capture_output=True, text=True, check=False)
            self.assertEqual(ran.returncode, 0, ran.stderr)
            value = json.loads(out.read_text(encoding="utf-8"))
        perf_summary_diff.validate_summary(value)
        returned: dict[str, Any] = value
        return returned

    def test_census_build_samples_native_aot_vfpu_time_per_family(self):
        value = self._run_aot_vfpu_harness(census=True)
        families = value["vfpu"]["aot_families"]
        self.assertEqual(families["status"], "sampled")
        rows = families["families"]
        self.assertEqual(rows["vfpu0"]["count"], 4096)
        self.assertEqual(rows["vfpu1"]["count"], 4096)
        self.assertEqual(sum(row["count"] for row in rows.values()), 8192)
        # Straight-line VFPU words are sampled once per stride; a word whose successor is not at
        # pc + 4 never yields a sample, so control flow cannot land in a family's time.
        self.assertEqual(rows["vfpu0"]["samples"], 4096 // families["stride"] - 1)
        self.assertEqual(rows["vfpu1"]["samples"], 0)
        self.assertEqual(rows["vfpu1"]["estimated_ns"], 0)
        self.assertGreater(families["baseline_samples"], 0)
        statuses = {row["metric"]: row["status"] for row in value["boundaries"]}
        self.assertEqual(statuses["aot_vfpu_time"], "sampled")

    def test_default_build_reports_aot_vfpu_time_not_compiled(self):
        value = self._run_aot_vfpu_harness(census=False)
        families = value["vfpu"]["aot_families"]
        self.assertEqual(families["status"], "not_compiled")
        statuses = {row["metric"]: row["status"] for row in value["boundaries"]}
        self.assertEqual(statuses["aot_vfpu_time"], "partial")

    def test_runtime_csv_exports_gpu_replay_counter_deltas(self):
        compiler = shutil.which("gcc")
        if compiler is None:
            self.skipTest("TOOLCHAIN_MISSING: gcc is not available")
        names = ["queue_submits", "batches", "draws", "snapshot_requests", "snapshot_copies",
                 "upload_ring_reservations", "upload_ring_bytes", "upload_ring_wraps",
                 "upload_ring_fallbacks", "snapshot_copy_px", "fallback_prims",
                 "fallback_stencil", "fallback_color_test", "fallback_logic_op",
                 "fallback_write_mask", "fallback_ram_fb", "fallback_wide_stride",
                 "fallback_mips", "fallback_line", "fallback_point",
                 "fallback_texture", "stencil_splits"]
        with scratch_dir.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "gpu_replay_harness.c"
            executable = root / ("gpu_replay_harness.exe" if os.name == "nt" else "gpu_replay_harness")
            # The reader stands in for the GPU backend's snapshot. The 100 queued before
            # sr_perf_init is the baseline, so the CSV must report only what moved after it.
            source.write_text(
                "#include \"perf.h\"\n"
                "static uint64_t counts[SR_PERF_GPU_REPLAY_COUNT];\n"
                "static void snapshot(uint64_t out[SR_PERF_GPU_REPLAY_COUNT]) {\n"
                "    for (unsigned i = 0; i < SR_PERF_GPU_REPLAY_COUNT; i++) out[i] = counts[i];\n"
                "}\n"
                "int main(void) {\n"
                "    counts[SR_PERF_GPU_QUEUE_SUBMITS] = 100;\n"
                "    sr_perf_set_gpu_replay_source(snapshot);\n"
                "    sr_perf_init();\n"
                "    counts[SR_PERF_GPU_QUEUE_SUBMITS] = 107;\n"
                "    counts[SR_PERF_GPU_DRAWS] = 3;\n"
                "    counts[SR_PERF_GPU_UPLOAD_RING_FALLBACKS] = 2;\n"
                "    counts[SR_PERF_GPU_SNAPSHOT_COPY_PX] = 4096;\n"
                "    counts[SR_PERF_GPU_FALLBACK_COLOR_TEST] = 5;\n"
                "    sr_perf_shutdown();\n"
                "    return 0;\n"
                "}\n",
                encoding="ascii",
            )
            compile_result = subprocess.run(
                [compiler, "-std=c11", "-I", str(ROOT / "src" / "rt"),
                 str(source), str(ROOT / "src" / "rt" / "perf.c"), "-o", str(executable)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            out_csv = root / "gpu.csv"
            env = os.environ.copy()
            env.update({"SR_PERF": "1", "SR_PERF_CSV": str(out_csv)})
            run = subprocess.run([str(executable)], env=env, capture_output=True, text=True,
                                 check=False)
            self.assertEqual(run.returncode, 0, run.stderr)
            with out_csv.open(newline="", encoding="utf-8") as handle:
                rows = list(csv.reader(handle))
            header = rows[0]
            self.assertGreaterEqual(len(rows), 2)
            expected = {"queue_submits": 7, "batches": 0, "draws": 3, "snapshot_requests": 0,
                        "snapshot_copies": 0, "upload_ring_reservations": 0,
                        "upload_ring_bytes": 0, "upload_ring_wraps": 0,
                        "upload_ring_fallbacks": 2, "snapshot_copy_px": 4096,
                        "fallback_prims": 0, "fallback_stencil": 0, "fallback_color_test": 5,
                        "fallback_logic_op": 0, "fallback_write_mask": 0, "fallback_ram_fb": 0,
                        "fallback_wide_stride": 0, "fallback_mips": 0, "fallback_line": 0,
                        "fallback_point": 0, "fallback_texture": 0, "stencil_splits": 0}
            for name in names:
                column = f"gpu_replay_{name}"
                self.assertIn(column, header)
                # The shutdown row carries the interval counts; every row has the same width.
                self.assertEqual(int(rows[-1][header.index(column)]), expected[name], column)
            for row in rows[1:]:
                self.assertEqual(len(header), len(row))

    def test_gpu_replay_baseline_is_seeded_when_the_source_registers_after_init(self):
        compiler = shutil.which("gcc")
        if compiler is None:
            self.skipTest("TOOLCHAIN_MISSING: gcc is not available")
        with scratch_dir.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "gpu_replay_late_harness.c"
            executable = root / ("gpu_replay_late_harness.exe" if os.name == "nt" else "gpu_replay_late_harness")
            # The CSV is opened by init, but the backend registers its reader afterwards (as
            # gegpu_init does). The 100 queued before registration must not show up as this
            # run's submits: registration seeds the baseline, so only the 7 after it count.
            source.write_text(
                "#include \"perf.h\"\n"
                "static uint64_t counts[SR_PERF_GPU_REPLAY_COUNT];\n"
                "static void snapshot(uint64_t out[SR_PERF_GPU_REPLAY_COUNT]) {\n"
                "    for (unsigned i = 0; i < SR_PERF_GPU_REPLAY_COUNT; i++) out[i] = counts[i];\n"
                "}\n"
                "int main(void) {\n"
                "    counts[SR_PERF_GPU_QUEUE_SUBMITS] = 100;\n"
                "    sr_perf_init();\n"
                "    sr_perf_set_gpu_replay_source(snapshot);\n"
                "    counts[SR_PERF_GPU_QUEUE_SUBMITS] = 107;\n"
                "    sr_perf_shutdown();\n"
                "    return 0;\n"
                "}\n",
                encoding="ascii",
            )
            compile_result = subprocess.run(
                [compiler, "-std=c11", "-I", str(ROOT / "src" / "rt"),
                 str(source), str(ROOT / "src" / "rt" / "perf.c"), "-o", str(executable)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            out_csv = root / "late.csv"
            env = os.environ.copy()
            env.update({"SR_PERF": "1", "SR_PERF_CSV": str(out_csv)})
            run = subprocess.run([str(executable)], env=env, capture_output=True, text=True,
                                 check=False)
            self.assertEqual(run.returncode, 0, run.stderr)
            with out_csv.open(newline="", encoding="utf-8") as handle:
                rows = list(csv.reader(handle))
            column = rows[0].index("gpu_replay_queue_submits")
            self.assertEqual(int(rows[-1][column]), 7)


if __name__ == "__main__":
    unittest.main()
