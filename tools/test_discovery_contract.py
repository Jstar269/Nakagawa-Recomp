# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for tools/discovery_contract.py parallel test execution and contract verification.

Covers:
1. Collection parity: serial and parallel produce identical test-ID sets.
2. Skip parity by reason, not count: identical skip-reason multisets across workers.
3. Worker-count invariance: identical results at multiple -j values.
4. Order independence: seed-based module shuffling yields invariant outcomes.
5. Failure and error detection: aggregator accurately captures failures, errors,
   and non-zero exit codes.
6. Worker import errors: syntax/import errors in worker processes are captured.
7. Serial lane isolation: _SERIAL_ONLY modules run sequentially after the parallel pool drains.
8. Worker-count resolution: an explicit -j is never overridden by --parallel.
"""

from __future__ import annotations

from collections import Counter
import contextlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))

import discovery_contract  # noqa: E402


class DiscoveryContractTests(unittest.TestCase):
    """Verify discovery_contract runner and parity gates using hermetic synthetic suites."""

    def tearDown(self) -> None:
        for k in list(sys.modules.keys()):
            if k.startswith("test_synth_"):
                sys.modules.pop(k, None)

    def _create_clean_synthetic_suite(self, base_dir: Path) -> dict[str, str]:
        """Create a multi-module synthetic suite with pass, method skips, and setUpClass skips."""
        mod1 = base_dir / "test_synth_alpha.py"
        mod1.write_text(
            """# synthetic module alpha
import unittest

class AlphaTests(unittest.TestCase):
    def test_alpha_pass_1(self):
        self.assertEqual(1 + 1, 2)

    def test_alpha_pass_2(self):
        self.assertTrue(True)

    @unittest.skip("skip reason alpha method")
    def test_alpha_skipped_method(self):
        self.fail("should not execute")


class AlphaClassSetUpSkipped(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        raise unittest.SkipTest("skip reason alpha setUpClass")

    def test_class_skip_item_1(self):
        self.fail("should not execute")

    def test_class_skip_item_2(self):
        self.fail("should not execute")
""",
            encoding="utf-8",
        )

        mod2 = base_dir / "test_synth_beta.py"
        mod2.write_text(
            """# synthetic module beta
import unittest

class BetaTests(unittest.TestCase):
    def test_beta_pass_1(self):
        self.assertIn("k", {"k": "v"})

    def test_beta_dynamic_skip(self):
        raise unittest.SkipTest("skip reason beta dynamic")
""",
            encoding="utf-8",
        )

        mod3 = base_dir / "test_synth_gamma.py"
        mod3.write_text(
            """# synthetic module gamma
import unittest

class GammaTests(unittest.TestCase):
    def test_gamma_pass_1(self):
        self.assertEqual("psp", "psp")
""",
            encoding="utf-8",
        )

        return {
            "test_synth_alpha.AlphaTests.test_alpha_skipped_method": "skip reason alpha method",
            "setUpClass (test_synth_alpha.AlphaClassSetUpSkipped)": "skip reason alpha setUpClass",
            "test_synth_beta.BetaTests.test_beta_dynamic_skip": "skip reason beta dynamic",
        }

    def test_collection_and_skip_parity_between_serial_and_parallel(self):
        """Serial and parallel execution must yield identical test ID sets and skip-reason multisets."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            expected_skips = self._create_clean_synthetic_suite(tmp_path)

            report_serial = discovery_contract._contract_report(
                execute=True,
                jobs=1,
                start_dir=tmp_path,
                serial_only=frozenset(),
            )
            report_parallel = discovery_contract._contract_report(
                execute=True,
                jobs=4,
                start_dir=tmp_path,
                serial_only=frozenset(),
            )

            # Assert parity using the contract assertion helper
            discovery_contract.assert_parity(report_serial, report_parallel)

            # Check individual contract assertions
            discovery_contract._assert_contract(
                report_serial, expected_skip_reasons=expected_skips
            )
            discovery_contract._assert_contract(
                report_parallel, expected_skip_reasons=expected_skips
            )

            # Verify collection IDs match exactly
            ids_serial = report_serial["inventory_b"]["ids"]
            ids_parallel = report_parallel["inventory_b"]["ids"]
            self.assertEqual(ids_serial, ids_parallel)
            self.assertEqual(len(ids_serial), 6)  # 4 passed + 1 method skip + 1 dynamic skip

            # Verify skip reasons match by multiset
            skips_serial = Counter(
                (r["id"], r["reason"]) for r in report_serial["skip_records"]
            )
            skips_parallel = Counter(
                (r["id"], r["reason"]) for r in report_parallel["skip_records"]
            )
            self.assertEqual(skips_serial, skips_parallel)
            self.assertEqual(len(skips_serial), 3)

    def test_skip_parity_fails_on_reason_mismatch(self):
        """assert_parity and _assert_contract must reject identical counts if reasons drift."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._create_clean_synthetic_suite(tmp_path)

            report1 = discovery_contract._contract_report(
                execute=True, jobs=1, start_dir=tmp_path, serial_only=frozenset()
            )
            report2 = json.loads(json.dumps(report1))

            # Alter a skip reason while keeping IDs and counts identical
            report2["skip_records"][0]["reason"] = "tampered reason string"
            report2["skip_reasons"][report2["skip_records"][0]["id"]] = "tampered reason string"

            with self.assertRaises(AssertionError) as ctx:
                discovery_contract.assert_parity(report1, report2)
            self.assertIn("Skip parity mismatch", str(ctx.exception))

    def test_worker_count_invariance(self):
        """Outcome, test IDs, and skip reasons must be invariant across different worker counts."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._create_clean_synthetic_suite(tmp_path)

            baseline = discovery_contract._contract_report(
                execute=True, jobs=1, start_dir=tmp_path, serial_only=frozenset()
            )

            for j in (2, 3, 4):
                with self.subTest(jobs=j):
                    run_j = discovery_contract._contract_report(
                        execute=True, jobs=j, start_dir=tmp_path, serial_only=frozenset()
                    )
                    discovery_contract.assert_parity(baseline, run_j)
                    discovery_contract._assert_contract(run_j)

    def test_order_independence_with_random_seeds(self):
        """Module submission order shuffling via --seed must produce invariant test outcomes."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._create_clean_synthetic_suite(tmp_path)

            baseline = discovery_contract._contract_report(
                execute=True, jobs=3, start_dir=tmp_path, seed=None, serial_only=frozenset()
            )

            for seed_val in (11, 42, 999, 1337):
                with self.subTest(seed=seed_val):
                    seeded_run = discovery_contract._contract_report(
                        execute=True,
                        jobs=3,
                        start_dir=tmp_path,
                        seed=seed_val,
                        serial_only=frozenset(),
                    )
                    discovery_contract.assert_parity(baseline, seeded_run)
                    discovery_contract._assert_contract(seeded_run)
                    self.assertEqual(seeded_run["seed"], seed_val)

    def test_aggregator_catches_failures_and_errors(self):
        """The parallel aggregator must accurately report failures, errors, and unsuccessful status."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)

            fail_mod = tmp_path / "test_synth_failing.py"
            fail_mod.write_text(
                """import unittest

class FailureTests(unittest.TestCase):
    def test_assertion_failure(self):
        self.assertEqual(1, 2, "intentional failure")

    def test_runtime_error(self):
        raise RuntimeError("intentional exception in test")

    def test_passing_alongside(self):
        self.assertTrue(True)
""",
                encoding="utf-8",
            )

            report = discovery_contract._contract_report(
                execute=True, jobs=2, start_dir=tmp_path, serial_only=frozenset(),
                quiet=True,
            )

            self.assertFalse(report["successful"])
            self.assertEqual(report["failures"], 1)
            self.assertEqual(report["errors"], 1)
            self.assertEqual(report["inventory_b"]["count"], 3)

            # _assert_contract must fail-closed on unsuccessful suite
            with self.assertRaises(ValueError) as ctx:
                discovery_contract._assert_contract(report)
            self.assertIn("canonical suite failed", str(ctx.exception))

    def test_worker_import_error_captured_in_report(self):
        """If a test module raises on import, the worker catches it and reports an error."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)

            broken_mod = tmp_path / "test_synth_broken_import.py"
            broken_mod.write_text(
                """# broken syntax or module-level exception
raise ImportError("simulated module import failure")
""",
                encoding="utf-8",
            )

            report = discovery_contract._contract_report(
                execute=True, jobs=2, start_dir=tmp_path, serial_only=frozenset(),
                quiet=True,
            )

            self.assertFalse(report["successful"])
            self.assertEqual(report["errors"], 1)
            with self.assertRaises(ValueError):
                discovery_contract._assert_contract(report)

    def test_serial_only_lane_executes_strictly_after_parallel_pool(self):
        """Modules in _SERIAL_ONLY must execute sequentially after all parallel workers have finished."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            # One file per event, each written by exactly one process: nothing is shared,
            # so overlapping modules cannot lose each other's events.
            timeline_dir = tmp_path / "timeline"
            timeline_dir.mkdir()

            timeline_code = f"""
import json, os, time, unittest

TIMELINE_DIR = r'{timeline_dir}'

def record_event(name, phase):
    with open(os.path.join(TIMELINE_DIR, name + '-' + phase + '.json'), 'x', encoding='utf-8') as f:
        json.dump({{'time': time.perf_counter()}}, f)
"""

            # Parallel module: runs, sleeps briefly
            (tmp_path / "test_synth_par1.py").write_text(
                timeline_code
                + """
class ParTests(unittest.TestCase):
    def test_par(self):
        record_event("par1", "start")
        time.sleep(0.08)
        record_event("par1", "end")
""",
                encoding="utf-8",
            )

            # Serial module 1
            (tmp_path / "test_synth_ser1.py").write_text(
                timeline_code
                + """
class SerTests1(unittest.TestCase):
    def test_ser1(self):
        record_event("ser1", "start")
        time.sleep(0.04)
        record_event("ser1", "end")
""",
                encoding="utf-8",
            )

            # Serial module 2
            (tmp_path / "test_synth_ser2.py").write_text(
                timeline_code
                + """
class SerTests2(unittest.TestCase):
    def test_ser2(self):
        record_event("ser2", "start")
        time.sleep(0.04)
        record_event("ser2", "end")
""",
                encoding="utf-8",
            )

            serial_set = frozenset({"test_synth_ser1", "test_synth_ser2"})
            report = discovery_contract._contract_report(
                execute=True, jobs=2, start_dir=tmp_path, serial_only=serial_set
            )
            self.assertTrue(report["successful"])
            self.assertEqual(report["inventory_b"]["count"], 3)

            def event(name: str, phase: str) -> float:
                path = timeline_dir / f"{name}-{phase}.json"
                self.assertTrue(path.is_file(), f"{name} recorded no {phase} event")
                return float(json.loads(path.read_text(encoding="utf-8"))["time"])

            par1_end = event("par1", "end")
            ser1_start = event("ser1", "start")
            ser1_end = event("ser1", "end")
            ser2_start = event("ser2", "start")
            ser2_end = event("ser2", "end")

            # Serial modules must start strictly AFTER the parallel pool module finishes
            self.assertGreaterEqual(
                ser1_start,
                par1_end,
                "ser1 started before parallel pool finished",
            )

            # Serial modules must execute sequentially without overlapping
            if ser1_start < ser2_start:
                self.assertGreaterEqual(
                    ser2_start,
                    ser1_end,
                    "ser2 started before ser1 finished",
                )
            else:
                self.assertGreaterEqual(
                    ser1_start,
                    ser2_end,
                    "ser1 started before ser2 finished",
                )

    def test_cli_invocation_on_synthetic_suite(self):
        """CLI invocation of discovery_contract.py succeeds on valid suite and fails on bad suite."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._create_clean_synthetic_suite(tmp_path)

            # Successful CLI run
            res_ok = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "tools" / "discovery_contract.py"),
                    "--run",
                    "-j",
                    "2",
                    "--start-dir",
                    str(tmp_path),
                    "--assert-contract",
                ],
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_ok.returncode, 0, res_ok.stderr)
            self.assertIn("Ran 6 tests", res_ok.stderr)

            # Failing CLI run
            (tmp_path / "test_synth_broken.py").write_text(
                "import unittest\nclass B(unittest.TestCase):\n def test_f(self): self.fail('fail')\n",
                encoding="utf-8",
            )
            res_fail = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "tools" / "discovery_contract.py"),
                    "--run",
                    "-j",
                    "2",
                    "--start-dir",
                    str(tmp_path),
                    "--assert-contract",
                ],
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_fail.returncode, 0)
            self.assertIn("FAILED", res_fail.stderr)

    def test_explicit_jobs_is_not_overridden_by_parallel(self):
        """-j N caps the pool even with --parallel; only its absence or -j 0 means every core."""
        cores = discovery_contract.os.cpu_count() or 1
        cases = [
            ((None, False), 1),
            ((None, True), cores),
            ((0, False), cores),
            ((0, True), cores),
            ((-1, False), cores),
            ((1, True), 1),
            ((3, True), 3),
            ((3, False), 3),
        ]
        for (requested, parallel), expected in cases:
            with self.subTest(requested=requested, parallel=parallel):
                self.assertEqual(
                    discovery_contract.resolve_jobs(requested, parallel=parallel), expected
                )

        # End to end through argument parsing: the reported worker count is the
        # capped one, not os.cpu_count().
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            (tmp_path / "test_synth_cap.py").write_text(
                "import unittest\nclass C(unittest.TestCase):\n def test_ok(self): pass\n",
                encoding="utf-8",
            )
            res = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "tools" / "discovery_contract.py"),
                    "--parallel",
                    "-j",
                    "2",
                    "--start-dir",
                    str(tmp_path),
                ],
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("(workers=2)", res.stderr)


class ContractReportingPinTests(unittest.TestCase):
    """Pin the report fields, refusals and CLI exit codes that a mutation survey found unguarded.

    Each test asserts a caller-visible result of ``tools/discovery_contract.py``: an
    inventory or execution report field, a ``ValueError``/``AssertionError`` from the
    contract helpers, or the CLI's exit code and output streams.  The synthetic suites
    are written into a temporary directory and hold project-authored tests only.
    """

    def tearDown(self) -> None:
        for k in list(sys.modules.keys()):
            if k.startswith("test_synth_"):
                sys.modules.pop(k, None)

    @staticmethod
    def _write(directory: Path, name: str, body: str) -> None:
        (directory / name).write_text(body, encoding="utf-8")

    @staticmethod
    def _cli(*args: str) -> "subprocess.CompletedProcess[str]":
        return subprocess.run(
            [sys.executable, str(ROOT / "tools" / "discovery_contract.py"), *args],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )

    def test_inventory_counts_every_collected_id_and_its_duplicates(self) -> None:
        """A load_tests hook that yields the same case twice is counted, and named as a duplicate."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_dup.py",
                "import unittest\n\n"
                "class Dup(unittest.TestCase):\n"
                "    def test_once(self):\n        pass\n\n"
                "class Single(unittest.TestCase):\n"
                "    def test_single(self):\n        pass\n\n"
                "def load_tests(loader, tests, pattern):\n"
                "    return unittest.TestSuite([\n"
                "        loader.loadTestsFromTestCase(Dup),\n"
                "        loader.loadTestsFromTestCase(Dup),\n"
                "        loader.loadTestsFromTestCase(Single),\n"
                "    ])\n",
            )

            report = discovery_contract._contract_report(execute=False, start_dir=tmp_path)
            inventory = report["inventory_a"]

            self.assertEqual(inventory["count"], 3)
            self.assertEqual(inventory["unique_count"], 2)
            self.assertEqual(inventory["duplicates"], {"test_synth_dup.Dup.test_once": 2})

    def test_module_level_skip_is_classified_apart_from_a_class_skip(self) -> None:
        """A setUpModule skip lands in module_level_skips, never in class_level_skips."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_zulu.py",
                "import unittest\n\n"
                "def setUpModule():\n"
                "    raise unittest.SkipTest('module skip reason')\n\n"
                "class ZuluTests(unittest.TestCase):\n"
                "    def test_zulu(self):\n        pass\n",
            )

            report = discovery_contract._contract_report(
                execute=True, jobs=1, start_dir=tmp_path, serial_only=frozenset()
            )

            self.assertEqual([r["id"] for r in report["module_level_skips"]], ["setUpModule (test_synth_zulu)"])
            self.assertEqual(report["class_level_skips"], [])
            self.assertEqual(report["module_a_only"], ["test_synth_zulu"])

    def test_loader_only_ids_report_their_module_and_class(self) -> None:
        """Loader-only IDs are attributed to the module and class that skipped them."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_alpha.py",
                "import unittest\n\n"
                "class AlphaTests(unittest.TestCase):\n"
                "    def test_alpha_pass(self):\n        pass\n\n"
                "class AlphaClassSetUpSkipped(unittest.TestCase):\n"
                "    @classmethod\n"
                "    def setUpClass(cls):\n"
                "        raise unittest.SkipTest('class skip reason')\n\n"
                "    def test_class_skip_item_1(self):\n        pass\n\n"
                "    def test_class_skip_item_2(self):\n        pass\n",
            )

            report = discovery_contract._contract_report(
                execute=True, jobs=1, start_dir=tmp_path, serial_only=frozenset()
            )

            self.assertEqual(
                report["a_only"],
                [
                    "test_synth_alpha.AlphaClassSetUpSkipped.test_class_skip_item_1",
                    "test_synth_alpha.AlphaClassSetUpSkipped.test_class_skip_item_2",
                ],
            )
            self.assertEqual(report["class_a_only"], ["test_synth_alpha.AlphaClassSetUpSkipped"])
            self.assertEqual(report["b_only"], [])
            self.assertEqual(report["module_b_only"], [])

    def test_default_pattern_leaves_a_non_test_file_uncollected(self) -> None:
        """With no pattern argument, only test_*.py is collected, so a helper's failing case never runs."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_one.py",
                "import unittest\n\n"
                "class OneTests(unittest.TestCase):\n"
                "    def test_one(self):\n        pass\n",
            )
            self._write(
                tmp_path,
                "helper_synth.py",
                "import unittest\n\n"
                "class HelperTests(unittest.TestCase):\n"
                "    def test_helper(self):\n"
                "        self.fail('a helper module is not a test module')\n",
            )

            report = discovery_contract._contract_report(
                execute=True, jobs=1, start_dir=tmp_path, serial_only=frozenset()
            )

            self.assertTrue(report["successful"])
            self.assertEqual(report["inventory_b"]["count"], 1)

    def test_a_module_name_reused_in_another_directory_is_rediscovered(self) -> None:
        """Cached modules are dropped first, so discovering the same file name elsewhere sees the new file."""
        with tempfile.TemporaryDirectory() as first_str, tempfile.TemporaryDirectory() as second_str:
            first, second = Path(first_str), Path(second_str)
            self._write(
                first,
                "test_synth_reused.py",
                "import unittest\n\n"
                "class A(unittest.TestCase):\n"
                "    def test_a(self):\n        pass\n",
            )
            self._write(
                second,
                "test_synth_reused.py",
                "import unittest\n\n"
                "class A(unittest.TestCase):\n"
                "    def test_a(self):\n        pass\n\n"
                "    def test_b(self):\n        pass\n",
            )

            before = discovery_contract._contract_report(execute=False, start_dir=first)
            after = discovery_contract._contract_report(execute=False, start_dir=second)

            self.assertEqual(before["inventory_a"]["count"], 1)
            self.assertEqual(after["inventory_a"]["count"], 2)

    def test_skip_records_are_sorted_by_id_and_reason(self) -> None:
        """The skip list is a deterministic ordering, not worker completion order."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            for name, reason in (("test_synth_aaa", "alpha reason"), ("test_synth_zzz", "zulu reason")):
                self._write(
                    tmp_path,
                    f"{name}.py",
                    "import unittest\n\n"
                    "class Skipped(unittest.TestCase):\n"
                    "    @classmethod\n"
                    "    def setUpClass(cls):\n"
                    f"        raise unittest.SkipTest('{reason}')\n\n"
                    "    def test_item(self):\n        pass\n",
                )

            report = discovery_contract._contract_report(
                execute=True, jobs=2, start_dir=tmp_path, serial_only=frozenset()
            )

            records = report["skip_records"]
            self.assertEqual(len(records), 2)
            self.assertEqual(records, sorted(records, key=lambda r: (r["id"], r["reason"])))
            self.assertEqual([r["id"] for r in records], sorted([r["id"] for r in records]))

    def test_contract_refuses_an_inventory_only_report(self) -> None:
        """--assert-contract is meaningless without an execution, so an inventory-only report is refused."""
        with self.assertRaises(ValueError) as ctx:
            discovery_contract._assert_contract({"successful": True})
        self.assertIn("--run", str(ctx.exception))

        discovery_contract._assert_contract({"execution_requested": True, "successful": True})

    def test_contract_refuses_an_id_only_the_execution_found(self) -> None:
        """An ID or module that the authoritative run started but the loader never collected fails closed."""
        for extra in ({"b_only": ["test_synth_extra.ExtraTests.test_x"]}, {"module_b_only": ["test_synth_extra"]}):
            with self.subTest(extra=extra):
                report = {"execution_requested": True, "successful": True, "b_only": [], **extra}
                with self.assertRaises(ValueError):
                    discovery_contract._assert_contract(report)

    def test_contract_refuses_a_loader_only_id_with_no_class_skip(self) -> None:
        """A loader-only ID is explained only by a class-level SkipTest on its own class."""
        report = {
            "execution_requested": True,
            "successful": True,
            "a_only": ["test_synth_alpha.AlphaTests.test_never_started"],
            "class_level_skips": [],
        }
        with self.assertRaises(ValueError) as ctx:
            discovery_contract._assert_contract(report)
        self.assertIn("test_synth_alpha.AlphaTests.test_never_started", str(ctx.exception))

        explained = {
            **report,
            "class_level_skips": [
                {"id": "setUpClass (test_synth_alpha.AlphaTests)", "reason": "class skip reason"}
            ],
        }
        discovery_contract._assert_contract(explained)

    def test_contract_refuses_a_skip_record_without_a_reason(self) -> None:
        """An empty skip reason cannot explain a collection difference."""
        report = {
            "execution_requested": True,
            "successful": True,
            "skip_records": [{"id": "test_synth_alpha.AlphaTests.test_skipped", "reason": ""}],
        }
        with self.assertRaises(ValueError) as ctx:
            discovery_contract._assert_contract(report)
        self.assertIn("empty reason", str(ctx.exception))

    def test_contract_compares_an_empty_expected_skip_map(self) -> None:
        """An empty expected map still means 'no skips', so an observed skip disagrees with it."""
        record = {"id": "test_synth_alpha.AlphaTests.test_skipped", "reason": "alpha reason"}
        report = {"execution_requested": True, "successful": True, "skip_records": [record]}

        with self.assertRaises(ValueError):
            discovery_contract._assert_contract(report, expected_skip_reasons={})

        discovery_contract._assert_contract(
            report, expected_skip_reasons={record["id"]: record["reason"]}
        )

    def test_parity_refuses_different_id_sets(self) -> None:
        """Two reports that started different tests are not a parity match."""
        base = {
            "inventory_b": {"ids": ["test_synth_alpha.AlphaTests.test_a"]},
            "skip_records": [],
            "failures": 0,
            "errors": 0,
            "skipped": 0,
            "successful": True,
        }
        other = json.loads(json.dumps(base))
        other["inventory_b"]["ids"] = ["test_synth_beta.BetaTests.test_b"]

        with self.assertRaises(AssertionError) as ctx:
            discovery_contract.assert_parity(base, other)
        self.assertIn("parity mismatch", str(ctx.exception))

        discovery_contract.assert_parity(base, json.loads(json.dumps(base)))

    def test_parity_compares_the_successful_flag(self) -> None:
        """Identical collection and skips are not parity when one run succeeded and the other did not."""
        base = {
            "inventory_b": {"ids": ["test_synth_alpha.AlphaTests.test_a"]},
            "skip_records": [],
            "failures": 0,
            "errors": 0,
            "skipped": 0,
            "successful": True,
        }
        failed = {**json.loads(json.dumps(base)), "successful": False}

        with self.assertRaises(AssertionError) as ctx:
            discovery_contract.assert_parity(base, failed)
        self.assertIn("successful", str(ctx.exception))

    def test_a_single_worker_runs_the_suite_in_this_process(self) -> None:
        """jobs=1 is the serial lane: the tests run in the calling process, not in a worker."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            pid_file = tmp_path / "pid.txt"
            self._write(
                tmp_path,
                "test_synth_pid.py",
                "import os\nimport pathlib\nimport unittest\n\n"
                f"OUT = pathlib.Path(r'{pid_file}')\n\n"
                "class PidTests(unittest.TestCase):\n"
                "    def test_pid(self):\n"
                "        OUT.write_text(str(os.getpid()), encoding='utf-8')\n",
            )

            report = discovery_contract._contract_report(
                execute=True, jobs=1, start_dir=tmp_path, serial_only=frozenset()
            )

            self.assertTrue(report["successful"])
            self.assertEqual(pid_file.read_text(encoding="utf-8"), str(os.getpid()))

    def test_a_directory_named_like_a_test_module_is_not_imported(self) -> None:
        """Only files are handed to the pool, so a directory matching the pattern is not an import error."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            (tmp_path / "test_synth_package.py").mkdir()
            self._write(
                tmp_path,
                "test_synth_real.py",
                "import unittest\n\n"
                "class RealTests(unittest.TestCase):\n"
                "    def test_real(self):\n        pass\n",
            )

            report = discovery_contract._contract_report(
                execute=True, jobs=2, start_dir=tmp_path, serial_only=frozenset(), quiet=True
            )

            self.assertTrue(report["successful"])
            self.assertEqual(report["errors"], 0)
            self.assertEqual(report["inventory_b"]["count"], 1)

    def test_report_names_the_workers_start_directory_pattern_and_command(self) -> None:
        """The report records the worker count, the canonical command and the discovery inputs it used."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_real.py",
                "import unittest\n\n"
                "class RealTests(unittest.TestCase):\n"
                "    def test_real(self):\n        pass\n",
            )

            report = discovery_contract._contract_report(
                execute=True,
                jobs=3,
                start_dir=tmp_path,
                pattern="test_synth_*.py",
                serial_only=frozenset(),
            )

            self.assertEqual(report["workers"], 3)
            self.assertEqual(
                report["canonical_command"],
                "python -m unittest discover -s tools -p 'test_*.py'",
            )
            self.assertEqual(report["discovery_start"], str(tmp_path))
            self.assertEqual(report["discovery_pattern"], "test_synth_*.py")

    def test_serial_run_reports_failures_and_a_failed_status(self) -> None:
        """The serial lane counts a failing test and reports the suite as unsuccessful."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_failing.py",
                "import unittest\n\n"
                "class FailingTests(unittest.TestCase):\n"
                "    def test_fails(self):\n"
                "        self.fail('intentional failure')\n",
            )

            report = discovery_contract._contract_report(
                execute=True, jobs=1, start_dir=tmp_path, serial_only=frozenset(), quiet=True
            )

            self.assertFalse(report["successful"])
            self.assertEqual(report["failures"], 1)
            self.assertEqual(report["errors"], 0)

    def test_quiet_suppresses_the_per_module_failure_lines(self) -> None:
        """quiet=True keeps a deliberately failing module from printing into a green run's stderr."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_failing.py",
                "import unittest\n\n"
                "class FailingTests(unittest.TestCase):\n"
                "    def test_fails(self):\n"
                "        self.fail('intentional failure')\n",
            )

            quiet_stream = io.StringIO()
            with contextlib.redirect_stderr(quiet_stream):
                quiet_report = discovery_contract._contract_report(
                    execute=True, jobs=2, start_dir=tmp_path, serial_only=frozenset(), quiet=True
                )
            self.assertFalse(quiet_report["successful"])
            self.assertEqual(quiet_stream.getvalue(), "")

            loud_stream = io.StringIO()
            with contextlib.redirect_stderr(loud_stream):
                discovery_contract._contract_report(
                    execute=True, jobs=2, start_dir=tmp_path, serial_only=frozenset()
                )
            self.assertIn("test_synth_failing", loud_stream.getvalue())

    def test_run_flag_alone_executes_the_suite_and_keeps_stdout_clean(self) -> None:
        """--run without --parallel still executes, prints the status line, and writes no JSON to stdout."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_real.py",
                "import unittest\n\n"
                "class RealTests(unittest.TestCase):\n"
                "    def test_real(self):\n        pass\n",
            )

            res = self._cli("--run", "--start-dir", str(tmp_path))

            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("Ran 1 tests", res.stderr)
            self.assertEqual(res.stdout, "")

    def test_a_failing_suite_exits_one_and_a_contract_violation_exits_two(self) -> None:
        """A red suite returns 1, while a failed --assert-contract returns the refusal code 2."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_failing.py",
                "import unittest\n\n"
                "class FailingTests(unittest.TestCase):\n"
                "    def test_fails(self):\n"
                "        self.fail('intentional failure')\n",
            )

            red = self._cli("--run", "--start-dir", str(tmp_path))
            self.assertEqual(red.returncode, 1, red.stderr)
            self.assertIn("FAILED", red.stderr)

            refused = self._cli("--run", "--assert-contract", "--start-dir", str(tmp_path))
            self.assertEqual(refused.returncode, 2, refused.stderr)

    def test_inventory_only_run_prints_json_and_no_status_line(self) -> None:
        """Without --run/--parallel/jobs the CLI prints the JSON inventory and nothing on stderr."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_real.py",
                "import unittest\n\n"
                "class RealTests(unittest.TestCase):\n"
                "    def test_real(self):\n        pass\n",
            )

            res = self._cli("--start-dir", str(tmp_path))

            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stderr, "")
            report = json.loads(res.stdout)
            self.assertFalse(report["execution_requested"])
            self.assertEqual(report["inventory_a"]["count"], 1)
            self.assertNotIn("successful", report)

    def test_output_file_is_rewritten_into_an_existing_directory(self) -> None:
        """A second --output to the same directory succeeds and reloads as the same report."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_real.py",
                "import unittest\n\n"
                "class RealTests(unittest.TestCase):\n"
                "    def test_real(self):\n        pass\n",
            )
            output = tmp_path / "reports" / "discovery.json"

            first = self._cli("--start-dir", str(tmp_path), "--output", str(output))
            self.assertEqual(first.returncode, 0, first.stderr)
            first_text = output.read_text(encoding="utf-8")

            second = self._cli("--start-dir", str(tmp_path), "--output", str(output))
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertEqual(output.read_text(encoding="utf-8"), first_text)
            self.assertEqual(json.loads(first_text)["inventory_a"]["count"], 1)

    def test_a_zero_worker_request_uses_the_mocked_core_count(self) -> None:
        """-j 0 means every core, and the count reaches the status line even without --parallel."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_real.py",
                "import unittest\n\n"
                "class RealTests(unittest.TestCase):\n"
                "    def test_real(self):\n        pass\n",
            )
            stream = io.StringIO()
            with mock.patch.object(discovery_contract.os, "cpu_count", return_value=8):
                with contextlib.redirect_stderr(stream):
                    code = discovery_contract.main(["-j", "0", "--start-dir", str(tmp_path)])

            self.assertEqual(code, 0, stream.getvalue())
            self.assertIn("(workers=8)", stream.getvalue())

    def test_jobs_default_when_the_core_count_is_unknown(self) -> None:
        """An unknown core count falls back to one worker instead of surfacing None."""
        with mock.patch.object(discovery_contract.os, "cpu_count", return_value=None):
            self.assertEqual(discovery_contract.resolve_jobs(None, parallel=True), 1)
            self.assertEqual(discovery_contract.resolve_jobs(0, parallel=False), 1)

    def test_cli_start_dir_default_is_the_tools_directory(self) -> None:
        """With no --start-dir the CLI discovers in tools/, as the module docstring documents."""
        with tempfile.TemporaryDirectory() as tmp_str:
            output = Path(tmp_str) / "discovery.json"

            res = self._cli("--output", str(output), "-p", "test_synth_absent.py")

            self.assertEqual(res.returncode, 0, res.stderr)
            report = json.loads(output.read_text(encoding="utf-8"))
            self.assertEqual(report["discovery_start"], str(ROOT / "tools"))
            self.assertEqual(report["inventory_a"]["count"], 0)

    def test_cli_pattern_default_is_the_test_prefix(self) -> None:
        """With no -p the CLI collects test_*.py only, so a helper file's failing case never runs."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            self._write(
                tmp_path,
                "test_synth_real.py",
                "import unittest\n\n"
                "class RealTests(unittest.TestCase):\n"
                "    def test_real(self):\n        pass\n",
            )
            self._write(
                tmp_path,
                "helper_synth.py",
                "import unittest\n\n"
                "class HelperTests(unittest.TestCase):\n"
                "    def test_helper(self):\n"
                "        self.fail('a helper module is not a test module')\n",
            )

            res = self._cli("--run", "--start-dir", str(tmp_path))

            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("Ran 1 tests", res.stderr)

    def test_a_start_dir_that_is_not_a_directory_refuses_with_exit_2(self) -> None:
        """A missing or non-directory --start-dir is refused by name, not by a traceback."""
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_path = Path(tmp_str)
            file_path = tmp_path / "README.md"
            file_path.write_text("not a directory\n", encoding="utf-8")

            for start_dir in (tmp_path / "missing", file_path):
                with self.subTest(start_dir=str(start_dir)):
                    result = self._cli("--start-dir", str(start_dir))

                    self.assertEqual(result.returncode, 2, result.stderr)
                    self.assertIn("start directory is not a directory", result.stderr)
                    self.assertIn(str(start_dir), result.stderr)
                    self.assertNotIn("Traceback", result.stderr)

    def test_a_relative_start_dir_is_checked_against_the_repository_root(self) -> None:
        """A relative --start-dir is resolved under the repository root before the check, not under the cwd."""
        name = "nk_start_dir_only_in_cwd"
        self.assertFalse((ROOT / name).exists())
        with tempfile.TemporaryDirectory() as tmp_str:
            (Path(tmp_str) / name).mkdir()
            result = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "discovery_contract.py"), "--start-dir", name],
                cwd=tmp_str,
                capture_output=True,
                text=True,
            )

            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn(str(ROOT / name), result.stderr)
            self.assertNotIn("Traceback", result.stderr)

    def test_an_existing_start_dir_still_runs(self) -> None:
        """The refusal above does not reject a real directory."""
        with tempfile.TemporaryDirectory() as tmp_str:
            result = self._cli("--start-dir", tmp_str)

            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('"discovery_start"', result.stdout)


if __name__ == "__main__":
    unittest.main()
