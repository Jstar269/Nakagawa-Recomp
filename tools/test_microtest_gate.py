# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Offline tests for tools/microtest_gate.py (no emulator runner or game module)."""

import contextlib
import io
import os
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))

import microtest_gate  # noqa: E402


class MicrotestGateTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = tmp.name

    def run_gate(self, *, step=5, written=None, runner_rc=0, diff_rc=0,
                 exit_error=None, argv=None):
        calls = []

        def fake_run(cmd, **kwargs):
            calls.append(cmd)
            return SimpleNamespace(returncode=runner_rc if len(calls) == 1 else diff_rc)

        patches = [
            patch.object(microtest_gate, "find_exit_syscall_pc",
                         side_effect=exit_error, return_value=0x1000),
            patch.object(microtest_gate, "first_syscall_step", return_value=step),
            patch.object(microtest_gate, "pre_exit_record_count", return_value=step),
            patch.object(microtest_gate, "write_truncated",
                         return_value=step if written is None else written),
            patch.object(microtest_gate.subprocess, "run", side_effect=fake_run),
        ]
        out, err = io.StringIO(), io.StringIO()
        with contextlib.ExitStack() as stack:
            for p in patches:
                stack.enter_context(p)
            stack.enter_context(contextlib.redirect_stdout(out))
            stack.enter_context(contextlib.redirect_stderr(err))
            rc = microtest_gate.main(argv or ["gate", "run.exe", "m.elf", "o.trace", self.dir])
        return rc, out.getvalue(), err.getvalue(), calls

    def test_matching_traces_pass(self):
        rc, out, _, calls = self.run_gate()
        self.assertEqual(rc, 0)
        self.assertIn("microtest gate OK", out)
        self.assertIn("--expect-stop=step-limit", calls[0])
        self.assertIn("--expect-steps", calls[1])

    def test_diverging_traces_fail(self):
        rc, out, _, _ = self.run_gate(diff_rc=1)
        self.assertEqual(rc, 1)
        self.assertNotIn("microtest gate OK", out)

    def test_runner_failure_fails(self):
        rc, _, err, calls = self.run_gate(runner_rc=3)
        self.assertEqual(rc, 2)
        self.assertIn("run_elf exit 3", err)
        self.assertEqual(len(calls), 1)

    def test_zero_pre_exit_instructions_is_not_evidence(self):
        rc, _, err, _ = self.run_gate(step=0)
        self.assertEqual(rc, 2)
        self.assertIn("step 0", err)

    def test_missing_syscall_in_trace_fails(self):
        rc, _, err, _ = self.run_gate(step=None)
        self.assertEqual(rc, 2)
        self.assertIn("no syscall", err)

    def test_short_truncated_trace_fails(self):
        rc, _, err, _ = self.run_gate(written=3)
        self.assertEqual(rc, 2)
        self.assertIn("carries 3 records", err)

    def test_malformed_module_fails(self):
        rc, _, err, calls = self.run_gate(exit_error=ValueError("missing exit_stub symbol"))
        self.assertEqual(rc, 1)
        self.assertIn("Exit resolution failed", err)
        self.assertEqual(calls, [])

    def test_garbage_module_file_is_rejected_without_mocks(self):
        bad = Path(self.dir) / "bad.elf"
        bad.write_bytes(b"not an elf" * 8)
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            rc = microtest_gate.main(["gate", "run.exe", str(bad), "o.trace", self.dir])
        self.assertEqual(rc, 1)
        self.assertIn("Exit resolution failed", err.getvalue())

    def test_wrong_argument_count_is_usage_error(self):
        rc, _, err, _ = self.run_gate(argv=["gate", "only-one"])
        self.assertEqual(rc, 2)
        self.assertIn("usage", err)

    def test_extra_arguments_are_usage_error(self):
        """Reject extra positional arguments so mistyped flags are not silently ignored."""
        rc, _, err, calls = self.run_gate(
            argv=["gate", "run.exe", "m.elf", "o.trace", self.dir, "extra"]
        )
        self.assertEqual(rc, 2)
        self.assertIn("usage", err)
        self.assertEqual(calls, [])

    def test_first_syscall_step_delegates_to_codegen_gate(self):
        """Public first_syscall_step helper must forward path and exit_pc to find the exit step."""
        oracle = Path(self.dir) / "oracle.trace"
        oracle.write_text(
            "0 pc=08900000 op=00000000\n"
            "1 pc=08900004 op=0008430c\n"
            "2 pc=08900008 op=0008430c\n",
            encoding="utf-8",
        )
        self.assertEqual(microtest_gate.first_syscall_step(str(oracle), 0x08900008), 2)
        self.assertIsNone(microtest_gate.first_syscall_step(str(oracle), 0x0890000C))

    def test_write_truncated_writes_exact_prefix(self):
        """Public write_truncated helper must emit exactly count records and return that count."""
        oracle = Path(self.dir) / "oracle.trace"
        out = Path(self.dir) / "truncated.trace"
        oracle.write_text(
            "0 pc=08900000 op=00000000\n"
            "1 pc=08900004 op=00000000\n"
            "2 pc=08900008 op=00000000\n"
            "3 pc=0890000c op=0008430c\n",
            encoding="utf-8",
        )
        written = microtest_gate.write_truncated(str(oracle), str(out), 3)
        self.assertEqual(written, 3)
        self.assertEqual(
            out.read_text(encoding="utf-8").splitlines(),
            [
                "0 pc=08900000 op=00000000",
                "1 pc=08900004 op=00000000",
                "2 pc=08900008 op=00000000",
            ],
        )

    def test_relative_input_paths_are_normalized_to_abspath(self):
        """Relative runner, module, and oracle paths must be resolved to absolute paths."""
        seen = {}
        calls = []

        def fake_find(mod):
            seen["module"] = mod
            return 0x1000

        def fake_step(orc, pc):
            seen["oracle"] = orc
            return 5

        def fake_run(cmd, **kwargs):
            calls.append(cmd)
            return SimpleNamespace(returncode=0)

        out, err = io.StringIO(), io.StringIO()
        with contextlib.ExitStack() as stack:
            stack.enter_context(patch.object(microtest_gate, "find_exit_syscall_pc", side_effect=fake_find))
            stack.enter_context(patch.object(microtest_gate, "first_syscall_step", side_effect=fake_step))
            stack.enter_context(patch.object(microtest_gate, "pre_exit_record_count", return_value=5))
            stack.enter_context(patch.object(microtest_gate, "write_truncated", return_value=5))
            stack.enter_context(patch.object(microtest_gate.subprocess, "run", side_effect=fake_run))
            stack.enter_context(contextlib.redirect_stdout(out))
            stack.enter_context(contextlib.redirect_stderr(err))
            rc = microtest_gate.main(["gate", "rel_run.exe", "rel_mod.elf", "rel_oracle.trace", self.dir])

        self.assertEqual(rc, 0)
        self.assertEqual(seen["module"], os.path.abspath("rel_mod.elf"))
        self.assertEqual(seen["oracle"], os.path.abspath("rel_oracle.trace"))
        self.assertEqual(calls[0][0], os.path.abspath("rel_run.exe"))
        self.assertEqual(calls[0][1], os.path.abspath("rel_mod.elf"))
        self.assertEqual(calls[0][2], os.path.abspath("rel_oracle.trace"))

    def test_missing_workdir_is_created(self):
        """Gate must create a nonexistent workdir before writing trace artifacts."""
        nested = os.path.join(self.dir, "nested", "work")
        self.assertFalse(os.path.exists(nested))
        rc, _, _, _ = self.run_gate(argv=["gate", "run.exe", "m.elf", "o.trace", nested])
        self.assertEqual(rc, 0)
        self.assertTrue(os.path.isdir(nested))

    def test_resolved_exit_pc_and_step_count_are_forwarded_and_announced(self):
        """Resolved exit PC and step count must flow to coverage, truncation, and stdout log."""
        seen = {}

        def fake_step(orc, pc):
            seen["first_syscall_step"] = (orc, pc)
            return 7

        def fake_cov(orc, count):
            seen["pre_exit_record_count"] = (orc, count)
            return count

        def fake_trunc(orc, out_path, count):
            seen["write_truncated"] = (orc, out_path, count)
            return count

        out, err = io.StringIO(), io.StringIO()
        with contextlib.ExitStack() as stack:
            stack.enter_context(patch.object(microtest_gate, "find_exit_syscall_pc", return_value=0x08901234))
            stack.enter_context(patch.object(microtest_gate, "first_syscall_step", side_effect=fake_step))
            stack.enter_context(patch.object(microtest_gate, "pre_exit_record_count", side_effect=fake_cov))
            stack.enter_context(patch.object(microtest_gate, "write_truncated", side_effect=fake_trunc))
            stack.enter_context(
                patch.object(microtest_gate.subprocess, "run", return_value=SimpleNamespace(returncode=0))
            )
            stack.enter_context(contextlib.redirect_stdout(out))
            stack.enter_context(contextlib.redirect_stderr(err))
            rc = microtest_gate.main(["gate", "run.exe", "m.elf", "o.trace", self.dir])

        self.assertEqual(rc, 0)
        expected_oracle = os.path.abspath("o.trace")
        expected_trunc = os.path.join(self.dir, "oracle_pre_exit.trace")
        self.assertEqual(seen["first_syscall_step"], (expected_oracle, 0x08901234))
        self.assertEqual(seen["pre_exit_record_count"], (expected_oracle, 7))
        self.assertEqual(seen["write_truncated"], (expected_oracle, expected_trunc, 7))
        self.assertIn(
            "first exit syscall at trace step 7; comparing the 7 preceding instructions",
            out.getvalue(),
        )

    def test_single_pre_exit_instruction_is_accepted(self):
        """A 1-instruction pre-exit trace is valid evidence and must not trigger the step-0 guard."""
        rc, out, _, _ = self.run_gate(step=1)
        self.assertEqual(rc, 0)
        self.assertIn("microtest gate OK", out)

    def test_incomplete_oracle_coverage_fails_before_truncation_and_execution(self):
        """A gapped or short oracle must fail with exit 2 before truncating or running the runner."""
        trunc_called = False
        calls = []

        def fake_trunc(*args):
            nonlocal trunc_called
            trunc_called = True
            return 5

        def fake_run(cmd, **kwargs):
            calls.append(cmd)
            return SimpleNamespace(returncode=0)

        out, err = io.StringIO(), io.StringIO()
        with contextlib.ExitStack() as stack:
            stack.enter_context(patch.object(microtest_gate, "find_exit_syscall_pc", return_value=0x1000))
            stack.enter_context(patch.object(microtest_gate, "first_syscall_step", return_value=5))
            stack.enter_context(
                patch.object(
                    microtest_gate,
                    "pre_exit_record_count",
                    side_effect=microtest_gate.CoverageError("gap at step 2"),
                )
            )
            stack.enter_context(patch.object(microtest_gate, "write_truncated", side_effect=fake_trunc))
            stack.enter_context(patch.object(microtest_gate.subprocess, "run", side_effect=fake_run))
            stack.enter_context(contextlib.redirect_stdout(out))
            stack.enter_context(contextlib.redirect_stderr(err))
            rc = microtest_gate.main(["gate", "run.exe", "m.elf", "o.trace", self.dir])

        self.assertEqual(rc, 2)
        self.assertIn("oracle pre-exit coverage is incomplete", err.getvalue())
        self.assertIn("gap at step 2", err.getvalue())
        self.assertFalse(trunc_called)
        self.assertEqual(calls, [])

    def test_overlong_truncated_trace_fails(self):
        """A truncated oracle with more records than syscall_step must be rejected with exit 2."""
        rc, _, err, calls = self.run_gate(step=5, written=6)
        self.assertEqual(rc, 2)
        self.assertIn("carries 6 records, required 5", err)
        self.assertEqual(calls, [])

    def test_runner_and_tracediff_command_lines_and_artifact_paths(self):
        """Runner and tracediff must receive exact positional paths, flags, and step budgets."""
        rc, _, _, calls = self.run_gate(step=5)
        self.assertEqual(rc, 0)
        self.assertEqual(len(calls), 2)
        expected_trunc = os.path.join(self.dir, "oracle_pre_exit.trace")
        expected_mine = os.path.join(self.dir, "ref.trace")
        expected_tracediff = os.path.join(
            os.path.dirname(os.path.abspath(microtest_gate.__file__)),
            "tracediff.py",
        )
        self.assertEqual(
            calls[0],
            [
                os.path.abspath("run.exe"),
                os.path.abspath("m.elf"),
                os.path.abspath("o.trace"),
                expected_mine,
                "5",
                "--expect-stop=step-limit",
            ],
        )
        self.assertEqual(
            calls[1],
            [
                sys.executable,
                expected_tracediff,
                "--strict-local",
                expected_trunc,
                expected_mine,
                "--expect-steps",
                "5",
            ],
        )

    def test_negative_runner_exit_code_fails(self):
        """A runner terminated by a signal (negative return code) must fail the gate with exit 2."""
        rc, _, err, calls = self.run_gate(runner_rc=-11)
        self.assertEqual(rc, 2)
        self.assertIn("run_elf exit -11", err)
        self.assertEqual(len(calls), 1)

    def test_tracediff_nonzero_exit_code_is_preserved(self):
        """Non-zero tracediff exit codes (such as 2) must be returned verbatim to the caller."""
        rc, out, _, _ = self.run_gate(diff_rc=2)
        self.assertEqual(rc, 2)
        self.assertNotIn("microtest gate OK", out)


if __name__ == "__main__":
    unittest.main()
