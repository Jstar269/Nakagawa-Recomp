# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Focused regressions for the strict LOCAL trace coverage contract.

The strict v2 hardware lane already refuses incomplete streams, but the local
codegen/microtest gates run without any PSP metadata and used to share the
permissive v1 loader. Equal lengths are not coverage, so an empty, gapped or
short oracle could previously be truncated into a still-matching comparison.
These tests lock the local contract:

* empty / header-only, arbitrary-header, duplicate, gapped and reordered index
  streams are rejected with a named nonzero status;
* a positive contiguous pair passes without PSP metadata;
* ``--expect-steps N`` requires exactly N records on BOTH sides;
* the first divergence is still reported for register, memory and opcode drift;
* the gate callers state the required length instead of truncating blindly.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.append(os.path.dirname(os.path.abspath(__file__)))
import codegen_gate  # noqa: E402
import microtest_gate  # noqa: E402

TRACEDIFF = Path(__file__).resolve().parent / "tracediff.py"
HEADER = ("# psp-recomp trace v1 oracle=interp target=fixture "
          "start_pc=0x08900000\n")
RECORDS = (
    "0 pc=0x08900000 op=0x24080001 r8=0x00000001\n"
    "1 pc=0x08900004 op=0x25080001 r8=0x00000002 m32[0x09ffff00]=0x00000002\n"
    "2 pc=0x08900008 op=0x0008430C r2=0x00000000\n"
)


class StrictLocalTraceCoverageTests(unittest.TestCase):
    """tools/tracediff.py --strict-local, driven as a subprocess like CI does."""

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="tracediff_local_")
        self.addCleanup(self._cleanup)

    def _cleanup(self):
        for name in os.listdir(self.dir):
            os.unlink(os.path.join(self.dir, name))
        os.rmdir(self.dir)

    def write(self, name, text):
        path = Path(self.dir) / name
        path.write_text(text, encoding="utf-8", newline="\n")
        return path

    def run_tool(self, path_a, path_b, expect_steps=None):
        command = [sys.executable, str(TRACEDIFF), "--strict-local", str(path_a), str(path_b)]
        if expect_steps is not None:
            command += ["--expect-steps", str(expect_steps)]
        proc = subprocess.run(command, capture_output=True, text=True)
        return proc.returncode, proc.stdout + proc.stderr

    def complete_pair(self):
        return self.write("a.trace", HEADER + RECORDS), self.write("b.trace", HEADER + RECORDS)

    def test_complete_positive_pair_passes_without_psp_metadata(self):
        a, b = self.complete_pair()
        rc, output = self.run_tool(a, b, expect_steps=3)
        self.assertEqual(rc, 0, output)
        self.assertIn("local traces identical", output)
        self.assertIn("3 steps covered", output)
        self.assertNotIn("v2", output)

    def test_header_only_stream_is_rejected(self):
        a = self.write("header-only-a.trace", HEADER)
        b = self.write("header-only-b.trace", HEADER)
        rc, output = self.run_tool(a, b)
        self.assertEqual(rc, 2, output)
        self.assertIn("carries no step records", output)

    def test_arbitrary_comment_header_is_rejected(self):
        a = self.write("comment-a.trace", "# runner note\n" + RECORDS)
        b = self.write("comment-b.trace", "# runner note\n" + RECORDS)
        rc, output = self.run_tool(a, b, expect_steps=3)
        self.assertEqual(rc, 2, output)
        self.assertIn("identity header", output)

    def test_duplicate_gap_and_reorder_indices_are_rejected(self):
        cases = {
            "duplicate": "0 pc=0x08900000 op=0x24080001 r8=0x00000001\n"
                         "0 pc=0x08900004 op=0x24080001 r8=0x00000002\n",
            "gap": "0 pc=0x08900000 op=0x24080001 r8=0x00000001\n"
                   "2 pc=0x08900008 op=0x0008430C r2=0x00000000\n",
            "reorder": "1 pc=0x08900004 op=0x24080001 r8=0x00000002\n"
                       "0 pc=0x08900000 op=0x24080001 r8=0x00000001\n",
        }
        for name, records in cases.items():
            with self.subTest(stream=name):
                a = self.write(f"{name}-a.trace", HEADER + records)
                b = self.write(f"{name}-b.trace", HEADER + records)
                rc, output = self.run_tool(a, b)
                self.assertEqual(rc, 2, output)
                self.assertIn("not contiguous", output)

    def test_required_coverage_shorter_on_either_side_is_rejected(self):
        a, b = self.complete_pair()
        rc, output = self.run_tool(a, b, expect_steps=4)
        self.assertEqual(rc, 2, output)
        self.assertIn("required coverage of 4 step records is incomplete: captured 3", output)

        short = self.write("short.trace", HEADER + "0 pc=0x08900000 op=0x24080001 r8=0x00000001\n")
        rc, output = self.run_tool(short, b, expect_steps=3)
        self.assertEqual(rc, 2, output)
        self.assertIn("captured 1", output)

    def test_unequal_lengths_are_rejected_without_a_stated_length(self):
        a, _ = self.complete_pair()
        short = self.write("short-unstated.trace",
                           HEADER + "0 pc=0x08900000 op=0x24080001 r8=0x00000001\n")
        for first, second in ((a, short), (short, a)):
            with self.subTest(first=first.name, second=second.name):
                rc, output = self.run_tool(first, second)
                self.assertEqual(rc, 2, output)
                self.assertIn("step count differs", output)

    def test_over_long_stream_is_rejected_when_length_is_stated(self):
        a, b = self.complete_pair()
        rc, output = self.run_tool(a, b, expect_steps=2)
        self.assertEqual(rc, 2, output)
        self.assertIn("exceeds the required 2 records", output)

    def test_non_positive_expected_length_is_a_usage_error(self):
        a, b = self.complete_pair()
        for value in ("0", "-1", "abc", "99999999999"):
            with self.subTest(value=value):
                rc, output = self.run_tool(a, b, expect_steps=value)
                self.assertEqual(rc, 2, output)
                self.assertIn("positive decimal record count", output)

    def test_identity_start_pc_mismatch_is_rejected(self):
        a, _ = self.complete_pair()
        other_header = ("# psp-recomp trace v1 oracle=recomp target=fixture "
                        "start_pc=0x08910000\n")
        b = self.write("other.trace", other_header + RECORDS)
        rc, output = self.run_tool(a, b, expect_steps=3)
        self.assertEqual(rc, 2, output)
        self.assertIn("start_pc differs", output)

    def test_first_divergence_is_still_reported(self):
        a, _ = self.complete_pair()
        for name, records, expected in (
            ("register", RECORDS.replace("r8=0x00000002", "r8=0x00000009"),
             "writes differ: A[r8=0x00000002] B[r8=0x00000009]"),
            ("memory", RECORDS.replace("m32[0x09ffff00]=0x00000002",
                                        "m32[0x09ffff00]=0x00000007"),
             "m32[0x09ffff00]=0x00000007"),
            ("opcode", RECORDS.replace("op=0x25080001", "op=0x25080003"),
             "op 0x25080001 vs 0x25080003"),
        ):
            with self.subTest(field=name):
                b = self.write(f"divergent-{name}.trace", HEADER + records)
                rc, output = self.run_tool(a, b, expect_steps=3)
                self.assertEqual(rc, 1, output)
                self.assertIn("DIVERGENCE at step 1, pc 0x08900004", output)
                self.assertIn(expected, output)

    def test_non_utf8_stream_is_rejected_as_malformed(self):
        a, _ = self.complete_pair()
        bad = Path(self.dir) / "not-utf8.trace"
        bad.write_bytes((HEADER + RECORDS).encode("utf-8") + b"3 pc=0x0890000c op=0x\xff\n")
        rc, output = self.run_tool(a, bad)
        self.assertEqual(rc, 2, output)
        self.assertIn("REJECTED", output)
        self.assertIn("not valid UTF-8", output)
        self.assertNotIn("Traceback", output)

    def test_legacy_v1_mode_is_unchanged_for_informational_callers(self):
        """The compatibility boundary is explicit: only gate callers opt in.

        tools/test_gate_exit_resolution.py keeps the legacy route authoritative
        for maintained informational callers; this test proves the strict local
        route is additional and does not redefine that route.
        """
        a = self.write("legacy-a.trace", HEADER + RECORDS)
        b = self.write("legacy-b.trace", HEADER + RECORDS)
        proc = subprocess.run([sys.executable, str(TRACEDIFF), str(a), str(b)],
                              capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("traces identical, 3 steps", proc.stdout)


class FunctionEntryDiffTests(unittest.TestCase):
    """tools/tracediff.py --function-entries (#2809): only the state a callee can see counts."""

    # The caller sets $s2 and $a0, calls 0x08900100 through a jal, and calls it again without
    # setting $a0. The first callee leaves its own scratch value in $a0 before it returns.
    STEPS = (
        "pc=0x08900000 op=0x24120005 r18=0x00000005",   # addiu s2, zero, 5
        "pc=0x08900004 op=0x0e240040 r31=0x0890000c",   # jal 0x08900100
        "pc=0x08900008 op=0x24040007 r4=0x00000007",    # addiu a0, zero, 7 (delay slot)
        "pc=0x08900100 op=0x24040063 r4=0x00000063",    # addiu a0, zero, 99: scratch
        "pc=0x08900104 op=0x03e00008",                  # jr ra
        "pc=0x08900108 op=0x00000000",
        "pc=0x0890000c op=0x0e240040 r31=0x08900014",   # jal 0x08900100
        "pc=0x08900010 op=0x00000000",
        "pc=0x08900100 op=0x03e00008",
        "pc=0x08900104 op=0x00000000",
    )

    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="tracediff_entries_")
        self.addCleanup(folder.cleanup)
        self.dir = Path(folder.name)

    def run_pair(self, steps_a, steps_b, *extra):
        paths = []
        for name, steps in (("a", steps_a), ("b", steps_b)):
            path = self.dir / f"{name}.trace"
            path.write_text(HEADER + "".join(f"{i} {step}\n" for i, step in enumerate(steps)),
                            encoding="utf-8", newline="\n")
            paths.append(str(path))
        proc = subprocess.run([sys.executable, str(TRACEDIFF), "--function-entries", *paths, *extra],
                              capture_output=True, text=True, check=False)
        self.assertNotIn("Traceback", proc.stderr)
        return proc.returncode, proc.stdout + proc.stderr

    def changed(self, index, old, new):
        steps = list(self.STEPS)
        self.assertIn(old, steps[index])
        steps[index] = steps[index].replace(old, new)
        return steps

    def test_equal_traces_agree(self):
        rc, output = self.run_pair(self.STEPS, self.STEPS)
        self.assertEqual((rc, output), (0, "OK: 2 function entries agree\n"))

    def test_a_wrong_saved_register_is_reported_at_the_first_entry(self):
        rc, output = self.run_pair(self.STEPS, self.changed(0, "r18=0x00000005", "r18=0x00000006"))
        self.assertEqual(rc, 1, output)
        self.assertIn("function entry 0 (A step 3, B step 3), pc 0x08900100: "
                      "r18 A=0x00000005 B=0x00000006", output)
        rc, output = self.run_pair(self.STEPS, self.changed(0, "r18=0x00000005", "r18=0x00000006"),
                                   "--ignore", "r18,r29")
        self.assertEqual(rc, 0, output)

    def test_a_stale_argument_register_is_not_reported(self):
        # Failing for the full comparison, which stops at the callee's scratch value.
        stale = self.changed(3, "r4=0x00000063", "r4=0x00000064")
        rc, output = self.run_pair(self.STEPS, stale)
        self.assertEqual((rc, output), (0, "OK: 2 function entries agree\n"))

    def test_a_wrong_argument_is_reported(self):
        rc, output = self.run_pair(self.STEPS, self.changed(2, "r4=0x00000007", "r4=0x00000008"))
        self.assertEqual(rc, 1, output)
        self.assertIn("r4 A=0x00000007 B=0x00000008", output)

    def test_an_argument_rewritten_with_its_own_value_still_counts(self):
        """Before the second call both sides set $a0 again: A to the value it held, so A's trace
        lists no change. The instruction word says that it was written."""
        def again(value):
            steps = list(self.STEPS)
            steps[7] = "pc=0x08900010 op=0x8fa40000" + value   # lw a0, 0(sp)
            return steps

        rc, output = self.run_pair(again(""), again(" r4=0x00000001"))
        self.assertEqual(rc, 1, output)
        self.assertIn("function entry 1", output)
        self.assertIn("r4 A=0x00000063 B=0x00000001", output)

    def test_a_rewrite_that_neither_trace_lists_still_counts(self):
        """The callee left another scratch value in $a0 on each side, and both sides then wrote $a0
        its own value again. Neither trace lists a change, so only the instruction word tells."""
        def side(scratch):
            steps = self.changed(3, "r4=0x00000063", f"r4=0x{scratch:08x}")
            steps[7] = "pc=0x08900010 op=0x8fa40000"   # lw a0, 0(sp)
            return steps

        rc, output = self.run_pair(side(0x63), side(0x64))
        self.assertEqual(rc, 1, output)
        self.assertIn("function entry 1", output)
        self.assertIn("r4 A=0x00000063 B=0x00000064", output)

    # The same calls, with the first callee calling 0x08900300 and then itself once.
    NESTED = (
        *STEPS[:3],
        "pc=0x08900100 op=0x0e2400c0 r31=0x08900108",   # jal 0x08900300
        "pc=0x08900104 op=0x24120009 r18=0x00000009",   # addiu s2, zero, 9 (delay slot)
        "pc=0x08900300 op=0x03e00008",
        "pc=0x08900304 op=0x00000000",
        "pc=0x08900108 op=0x0e240040 r31=0x08900110",   # jal 0x08900100
        "pc=0x0890010c op=0x00000000",
        "pc=0x08900100 op=0x03e00008",
        "pc=0x08900104 op=0x24120005 r18=0x00000005",
        "pc=0x08900110 op=0x03e00008 r31=0x0890000c",
        "pc=0x08900114 op=0x00000000",
        *STEPS[6:],
    )
    HOSTED = (*STEPS[:3], *STEPS[6:])   # the host runs the first call: no step inside it

    def test_a_call_that_one_side_runs_in_the_host_is_compared_at_its_entry(self):
        for a, b in ((self.NESTED, self.HOSTED), (self.HOSTED, self.NESTED)):
            rc, output = self.run_pair(a, b)
            self.assertEqual((rc, output), (
                0, "NOT COMPARED: what ran inside 1 call(s) that only one trace stepped into\n"
                   "OK: 2 function entries agree\n"))
        # Both in the host: still an entry on each side.
        rc, output = self.run_pair(self.HOSTED, self.HOSTED)
        self.assertEqual((rc, output), (0, "OK: 2 function entries agree\n"))

    def test_a_fault_at_or_after_a_hosted_call_is_reported(self):
        hosted = list(self.HOSTED)
        hosted[2] = hosted[2].replace("r4=0x00000007", "r4=0x00000008")
        rc, output = self.run_pair(self.NESTED, hosted)
        self.assertEqual(rc, 1, output)
        self.assertIn("function entry 0 (A step 3, B step 3), pc 0x08900100: "
                      "r4 A=0x00000007 B=0x00000008", output)
        # The host returned with another $s2, which the next function sees.
        hosted = list(self.HOSTED)
        hosted[3] += " r18=0x00000006"
        rc, output = self.run_pair(self.NESTED, hosted)
        self.assertEqual(rc, 1, output)
        self.assertIn("function entry 1 (A step 15, B step 5), pc 0x08900100: "
                      "r18 A=0x00000005 B=0x00000006", output)
        # A different function was called.
        hosted = list(self.HOSTED)
        hosted[1] = hosted[1].replace("0x0e240040", "0x0e240080")
        rc, output = self.run_pair(self.NESTED, hosted)
        self.assertEqual(rc, 1, output)
        self.assertIn("A enters 0x08900100, B enters 0x08900200", output)

    def test_a_hosted_call_through_a_register_takes_its_address_from_the_trace(self):
        def through_t9(steps, shown):
            steps = list(steps)
            steps[1] = "pc=0x08900004 op=0x0320f809 r31=0x0890000c" + shown   # jalr t9
            return steps

        stepped = through_t9(self.STEPS, "")
        for shown, wanted in (("", 0), (" r25=0x08900100", 0), (" r25=0x08900200", 1)):
            hosted = through_t9(self.HOSTED, "")
            hosted[0] += shown
            rc, output = self.run_pair(stepped, hosted)
            self.assertEqual(rc, wanted, output)
        self.assertIn("B enters 0x08900200", output)

    def test_a_conditional_call_that_is_not_taken_enters_nothing(self):
        steps = list(self.STEPS)
        steps[0:0] = ["pc=0x088ffff8 op=0x04500041 r31=0x08900000",   # bltzal v0, not taken
                      "pc=0x088ffffc op=0x00000000"]
        rc, output = self.run_pair(steps, steps)
        self.assertEqual((rc, output), (0, "OK: 2 function entries agree\n"))

    def test_a_different_callee_and_a_short_trace_are_reported(self):
        other = self.changed(8, "pc=0x08900100", "pc=0x08900200")
        rc, output = self.run_pair(self.STEPS, other)
        self.assertEqual(rc, 1, output)
        self.assertIn("function entry 1 (A step 8, B step 8): A enters 0x08900100, B enters 0x08900200",
                      output)
        rc, output = self.run_pair(self.STEPS, self.STEPS[:6])
        self.assertEqual(rc, 1, output)
        self.assertIn("B ends after 1 function entries; A enters 0x08900100 at step 8", output)

    def test_a_value_one_trace_never_showed_is_counted_not_passed_over(self):
        rc, output = self.run_pair(self.STEPS, self.changed(0, " r18=0x00000005", ""))
        self.assertEqual(rc, 0, output)
        self.assertIn("NOT COMPARED: 2 register values that one trace never showed", output)

    def test_a_pc_read_is_no_entry_and_no_entry_is_no_evidence(self):
        pc_read = ("pc=0x08900000 op=0x0e240002 r31=0x08900008",   # jal .+8
                   "pc=0x08900004 op=0x00000000", "pc=0x08900008 op=0x00000000")
        rc, output = self.run_pair(pc_read, pc_read)
        self.assertEqual(rc, 2, output)
        self.assertIn("neither trace enters a function through a call", output)

    def test_bad_input_is_refused(self):
        rc, output = self.run_pair(("pc=0x08900000",), self.STEPS)
        self.assertEqual(rc, 2, output)
        rc, output = self.run_pair(self.STEPS, self.STEPS, "--ignore", "r8,zz")
        self.assertEqual(rc, 2, output)
        self.assertIn("--ignore names no compared register: zz", output)


class GateRequiredCoverageTests(unittest.TestCase):
    """The gate callers must state the length they require, not just truncate."""

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="gate_coverage_")
        self.addCleanup(self._cleanup)

    def _cleanup(self):
        for root, _, files in os.walk(self.dir):
            for name in files:
                os.unlink(os.path.join(root, name))
        os.rmdir(self.dir)

    def write_oracle(self, name, indices, exit_index=None):
        """Write a real oracle trace; ``exit_index`` carries the exit syscall."""
        lines = [HEADER]
        for index in indices:
            is_exit = index == exit_index
            op = "0x0008430C" if is_exit else "0x24080001"
            lines.append(f"{index} pc=0x{0x08900000 + 4 * index:08x} "
                         f"op={op} r8=0x0000000{index}\n")
        path = Path(self.dir) / name
        path.write_text("".join(lines), encoding="utf-8", newline="\n")
        return path

    def test_pre_exit_record_count_rejects_an_incomplete_oracle(self):
        gapped = self.write_oracle("gapped.trace", (0, 2, 3))
        with self.assertRaises(codegen_gate.CoverageError) as caught:
            codegen_gate.pre_exit_record_count(gapped, 3)
        self.assertIn("required pre-exit coverage is 3 records", str(caught.exception))
        self.assertIn("supplied 2", str(caught.exception))

    def test_pre_exit_record_count_accepts_a_complete_oracle(self):
        complete = self.write_oracle("complete.trace", (0, 1, 2, 3, 4))
        self.assertEqual(codegen_gate.pre_exit_record_count(complete, 3), 3)

    def test_truncate_reports_how_many_records_it_wrote(self):
        complete = self.write_oracle("count.trace", (0, 1, 2, 3))
        out = Path(self.dir) / "truncated.trace"
        self.assertEqual(codegen_gate.truncate(complete, out, 3), 3)
        self.assertEqual(microtest_gate.write_truncated(complete, out, 2), 2)

    def test_microtest_gate_refuses_an_incomplete_pre_exit_range(self):
        """A gapped oracle must not reach the comparator at all."""
        oracle = self.write_oracle("microtest-gapped.trace", (0, 2, 3), exit_index=3)
        with mock.patch.object(microtest_gate, "find_exit_syscall_pc",
                               return_value=0x0890000C), \
             mock.patch.object(microtest_gate.subprocess, "run") as runner:
            rc = microtest_gate.main(["microtest_gate.py", "run_elf.exe", "m.elf",
                                      str(oracle), self.dir])
        self.assertEqual(rc, 2)
        runner.assert_not_called()

    def test_microtest_gate_states_the_required_length_to_the_comparator(self):
        oracle = self.write_oracle("microtest-complete.trace", (0, 1, 2, 3), exit_index=3)
        completed = subprocess.CompletedProcess(args=[], returncode=0, stdout="", stderr="")
        with mock.patch.object(microtest_gate, "find_exit_syscall_pc",
                               return_value=0x0890000C), \
             mock.patch.object(microtest_gate.subprocess, "run",
                               return_value=completed) as runner:
            rc = microtest_gate.main(["microtest_gate.py", "run_elf.exe", "m.elf",
                                      str(oracle), self.dir])
        self.assertEqual(rc, 0)
        commands = [call.args[0] for call in runner.call_args_list]
        self.assertTrue(
            any("--strict-local" in command
                and command[-2:] == ["--expect-steps", "3"]
                for command in commands), commands)

    def test_microtest_gate_names_a_runner_stop_before_the_budget(self):
        oracle = self.write_oracle("microtest-fault.trace", (0, 1, 2, 3), exit_index=3)
        faulted = subprocess.CompletedProcess(args=[], returncode=4, stdout="", stderr="")
        with mock.patch.object(microtest_gate, "find_exit_syscall_pc",
                               return_value=0x0890000C), \
             mock.patch.object(microtest_gate.subprocess, "run",
                               return_value=faulted) as runner:
            rc = microtest_gate.main(["microtest_gate.py", "run_elf.exe", "m.elf",
                                      str(oracle), self.dir])
        self.assertEqual(rc, 2)
        # The comparator never runs on a reference trace the runner did not finish.
        self.assertEqual(runner.call_count, 1)

    def test_microtest_gate_refuses_a_zero_pre_exit_fixture(self):
        oracle = self.write_oracle("microtest-zero.trace", (0,), exit_index=0)
        with mock.patch.object(microtest_gate, "find_exit_syscall_pc",
                               return_value=0x08900000), \
             mock.patch.object(microtest_gate.subprocess, "run") as runner:
            rc = microtest_gate.main(["microtest_gate.py", "run_elf.exe", "m.elf",
                                      str(oracle), self.dir])
        self.assertEqual(rc, 2)
        runner.assert_not_called()


if __name__ == "__main__":
    unittest.main()
