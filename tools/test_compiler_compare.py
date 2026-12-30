#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Contract tests for the GCC/Clang comparison and its correctness veto."""

from __future__ import annotations

import contextlib
import json
import io
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from typing import TYPE_CHECKING, Any, Callable, NotRequired, TypedDict, cast

# The repository root, so ``tools.`` imports also resolve when this file runs as a script.
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))
if TYPE_CHECKING:
    from tools import compiler_compare
else:
    import compiler_compare  # noqa: E402


class _TimedWorkloadResult(TypedDict):
    status: str
    summary: str | None
    note: NotRequired[str]
    output: str


class MeasurementTrialIsolationTests(unittest.TestCase):
    def test_reused_trial_root_drops_old_events_and_build_outputs(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            build_root = Path(temporary) / "build"
            trial_root = build_root / "trial-1"
            trial_root.mkdir(parents=True)
            events_path = trial_root / "compiler_events.jsonl"
            stale_events = (
                {"category": "compile", "generated_c": True, "duration_s": 90.0,
                 "peak_working_set_bytes": 900_000, "compiler": "stale",
                 "argv": ["-O0", "-c", "old.c"]},
                {"category": "link", "duration_s": 80.0, "compiler": "stale",
                 "argv": ["-O0", "-o", "old.exe"]},
            )
            events_path.write_text("".join(json.dumps(event) + "\n" for event in stale_events),
                                   encoding="utf-8")
            (trial_root / "old.o").write_bytes(b"old object")
            (trial_root / "old.exe").write_bytes(b"old executable")
            wrote_events = False

            def fake_run(command, *, env):
                nonlocal wrote_events
                if not wrote_events:
                    event_path = Path(env["NK_COMPILER_COMPARE_EVENTS"])
                    compiler_compare._append_event(event_path, {
                        "category": "compile", "generated_c": True, "duration_s": 2.5,
                        "peak_working_set_bytes": 12_345, "compiler": "fresh",
                        "argv": ["-O0", "-c", "new.c"],
                    })
                    compiler_compare._append_event(event_path, {
                        "category": "link", "duration_s": 0.75, "compiler": "fresh",
                        "argv": ["-O0", "-o", "new.exe"],
                    })
                    root = Path(env["NK_COMPILER_COMPARE_BUILD_ROOT"])
                    (root / "new.o").write_bytes(b"new object")
                    (root / "new.exe").write_bytes(b"new executable")
                    wrote_events = True
                return compiler_compare.Outcome(0, "PASS\n", 0.001)

            with mock.patch.object(compiler_compare, "_run", side_effect=fake_run), \
                    mock.patch.object(compiler_compare, "_wrapper_cc", return_value="/fake/wrapper"):
                trials = compiler_compare._measurement_trials(
                    "/fake/compiler", "/fake/make", "python", {"CFLAGS": "-O0"},
                    build_root, 1, env={},
                )

        record = trials[0]
        self.assertEqual(record["generated_c_compile_wall_seconds"], 2.5)
        self.assertEqual(record["link_wall_seconds"], 0.75)
        self.assertEqual(record["peak_working_set_bytes"], 12_345)
        self.assertEqual(record["object_bytes"], len(b"new object"))
        self.assertEqual(record["executable_bytes"], len(b"new executable"))


class SemanticOutputTests(unittest.TestCase):
    """What the hash compares is the guest's output, whichever compiler built it."""

    def test_a_host_pointer_that_glibc_prefixes_again_is_normalised(self) -> None:
        first, second = (compiler_compare._normalise_semantic_output(
            f"sr_load_segment: vaddr=0x08900000 len=0x00002140 SR_HOST={pointer}\n", Path("unused"))
            for pointer in ("0x0x7f89d5cff010", "0x000001d2e4a70010"))
        self.assertEqual(first, second)
        self.assertIn("vaddr=0x08900000 len=0x00002140 SR_HOST=<HOST_ADDR>\n", first)

    def test_the_build_s_digests_and_the_host_s_frame_count_are_not_the_guest_s(self) -> None:
        texts = [f"generated profile: {digest}\nruntime profile: {digest}\ncodegen profile: {digest}\n"
                 f"SMOKE set_framebuf=60 host_present={shown} pixels=EXACT\n"
                 for digest, shown in (("2811e8701199075463a9", "32,31"), ("64d3cee789db6decd65e", "31,32"))]
        first, second = (compiler_compare._normalise_semantic_output(text, Path("unused")) for text in texts)
        self.assertEqual(first, second)
        self.assertIn("set_framebuf=60 host_present=<HOST_TIME> pixels=EXACT", first)
        self.assertNotEqual(first, compiler_compare._normalise_semantic_output(
            texts[0].replace("set_framebuf=60", "set_framebuf=59"), Path("unused")))

    def test_programs_without_a_suffix_are_counted_once_and_only_inside_the_trial(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary) / "trial"
            root.mkdir()
            for name in ("smoke", "tool.exe", "smoke.o"):
                (root / name).write_bytes(b"x")
            (Path(temporary) / "outside").write_bytes(b"x")
            links = [{"argv": ["-o", str(path)]} for path in
                     (root / "smoke", root / "smoke", root / "tool.exe", root / "gone", Path(temporary) / "outside")]
            self.assertEqual({path.name for path in compiler_compare._executables(root, links)},
                             {"smoke", "tool.exe"})

    def test_every_link_of_an_lld_row_uses_lld(self) -> None:
        with tempfile.TemporaryDirectory() as temporary, \
                mock.patch.dict(os.environ, {"NK_COMPILER_COMPARE_EVENTS": str(Path(temporary) / "events.jsonl"),
                                             "NK_COMPILER_COMPARE_BUILD_ROOT": temporary,
                                             "NK_COMPILER_COMPARE_LINKER": "lld"}), \
                mock.patch.object(compiler_compare.subprocess, "Popen") as popen:
            popen.return_value.wait.return_value = 0
            popen.return_value.pid = os.getpid()
            for arguments in (["-o", "helper", "helper.c"], ["-fuse-ld=lld", "-o", "a", "a.o"], ["-c", "a.c"]):
                compiler_compare._compiler_wrapper(["--_compiler-wrapper", "--compiler", "cc", "--", *arguments])
        self.assertEqual([call.args[0][1:].count("-fuse-ld=lld") for call in popen.call_args_list], [1, 1, 0])

    def test_a_result_without_a_final_newline_counts_even_before_a_diagnostic(self) -> None:
        diagnostic = "/bin/sh: 1: python -I compiler_compare.py --_compiler-wrapper --compiler /x/gcc --: not found"
        first, second = (compiler_compare._semantic_digest([("cosim", result + diagnostic)], Path("unused"))
                         for result in ("acc=0x00000001", "acc=0xdeadbeef"))
        self.assertNotEqual(first, second)

    def _wrap(self, work: Path, code: str) -> subprocess.CompletedProcess[str]:
        # A stand-in compiler: the wrapper's `--compiler` is Python, and its first argument the code.
        env = {**os.environ, "NK_COMPILER_COMPARE_EVENTS": str(work / "events.jsonl"),
               "NK_COMPILER_COMPARE_BUILD_ROOT": str(work)}
        return subprocess.run(
            [sys.executable, "-I", str(Path(compiler_compare.__file__).resolve()), "--_compiler-wrapper",
             "--compiler", sys.executable, "--", "-c", code], env=env, capture_output=True, text=True, timeout=60)

    def test_warnings_stay_out_of_the_fixture_output_and_errors_do_not(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            warned = self._wrap(work, "import sys; sys.stderr.write('x.c:1: warning: w\\n')")
            self.assertEqual((warned.returncode, warned.stderr), (0, ""))
            self.assertIn("x.c:1: warning: w", (work / "compiler_diagnostics.txt").read_text(encoding="utf-8"))
            failed = self._wrap(work, "import sys; sys.exit('x.c:1: error: e')")
            self.assertEqual(failed.returncode, 1)
            self.assertIn("x.c:1: error: e", failed.stderr)


class SubprocessTimeoutTests(unittest.TestCase):
    def test_timeout_becomes_a_named_failed_outcome_with_partial_output(self) -> None:
        timeout = subprocess.TimeoutExpired(["fake-compiler"], 10, output=b"partial output")
        with mock.patch.object(compiler_compare.subprocess, "run", side_effect=timeout) as run:
            outcome = compiler_compare._run(["fake-compiler"], env={})
        self.assertIsNone(outcome.returncode)
        self.assertIn("timed out", outcome.output)
        self.assertIn("partial output", outcome.output)
        self.assertEqual(run.call_args.kwargs["timeout"],
                         compiler_compare.COMMAND_TIMEOUT_SECONDS)


class ProcessTreeSamplingTests(unittest.TestCase):
    def test_process_api_bindings_are_reused_across_samples(self) -> None:
        rows = ((1, 0), (2, 1), (3, 2))
        cursor = {"index": 0}

        def advance(_snapshot, entry_pointer):
            if cursor["index"] == len(rows):
                return False
            entry = entry_pointer._obj
            entry.th32ProcessID, entry.th32ParentProcessID = rows[cursor["index"]]
            cursor["index"] += 1
            return True

        kernel = mock.Mock()
        kernel.CreateToolhelp32Snapshot.return_value = 7
        kernel.Process32FirstW.side_effect = lambda snapshot, entry: (
            cursor.update(index=0) or advance(snapshot, entry))
        kernel.Process32NextW.side_effect = advance
        kernel.OpenProcess.side_effect = lambda _access, _inherit, pid: pid + 100
        kernel.CloseHandle.return_value = True
        psapi = mock.Mock()

        def memory_info(_process, counters_pointer, _size):
            counters_pointer._obj.WorkingSetSize = _process
            return True

        psapi.GetProcessMemoryInfo.side_effect = memory_info
        api_loader = mock.Mock(side_effect=lambda name, **_kwargs:
                               kernel if name == "kernel32" else psapi)
        had_cached_apis = hasattr(compiler_compare, "_PROCESS_APIS")
        previous_apis = getattr(compiler_compare, "_PROCESS_APIS", None)
        try:
            if had_cached_apis:
                compiler_compare._PROCESS_APIS = None
            with mock.patch.object(compiler_compare.sys, "platform", "win32"), \
                    mock.patch.object(compiler_compare.ctypes, "WinDLL", api_loader, create=True):
                first = compiler_compare._process_tree_working_set(1)
                cursor["index"] = 0
                second = compiler_compare._process_tree_working_set(1)
        finally:
            if had_cached_apis:
                compiler_compare._PROCESS_APIS = previous_apis
        self.assertEqual((first, second), (306, 306))
        self.assertEqual(api_loader.call_count, 2)

    def test_procfs_sample_sums_the_resident_pages_of_the_tree_only(self) -> None:
        # pid, command, parent, resident pages. A command may hold spaces and parentheses.
        rows = ((10, "cc", 1, 3), (11, "cc1 (x) y", 10, 40), (12, "as", 11, 5), (99, "other", 1, 7000))
        with tempfile.TemporaryDirectory() as temporary:
            proc = Path(temporary)
            (proc / "meminfo").write_text("not a process", encoding="ascii")
            (proc / "13").mkdir()  # a process that ended before its stat was read
            for pid, command, parent, pages in rows:
                (proc / str(pid)).mkdir()
                (proc / str(pid) / "stat").write_text(
                    f"{pid} ({command}) S {parent} " + "0 " * 19 + f"{pages} 0 0\n", encoding="ascii")
            with mock.patch.object(compiler_compare.os, "sysconf", return_value=4096, create=True):
                self.assertEqual(compiler_compare._procfs_process_tree_working_set(10, proc), 48 * 4096)
                with self.assertRaisesRegex(OSError, "resident-set"):
                    compiler_compare._procfs_process_tree_working_set(500, proc)

    @unittest.skipUnless(sys.platform.startswith("linux"), "reads the live /proc of Linux")
    def test_a_live_child_is_sampled_on_linux(self) -> None:
        # Right after its exec the kernel reports a resident set of 0 pages: wait until the child is up.
        with subprocess.Popen([sys.executable, "-c", "print(flush=True); input()"],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
            try:
                assert child.stdout is not None
                child.stdout.readline()
                self.assertGreater(compiler_compare._process_tree_working_set(child.pid), 100_000)
            finally:
                child.communicate(b"\n")


class FakeToolchain:
    """Fake compiler, linker and Make output without executing a build."""

    def __init__(self, *, available: tuple[str, ...] = ("gcc", "clang"),
                 failing_gate: str | None = None) -> None:
        self.available = available
        self.failing_gate = failing_gate
        self.workload_status = compiler_compare.GATE_PASS
        # (compiler path, trial index) -> semantic_sha256; every trial agrees by default.
        self.semantic_hash: Callable[[str, int], str] = lambda _compiler, _index: "a" * 64
        self.gate_calls: list[str] = []
        self.measurement_calls: list[tuple[str, Path]] = []
        self.workload_calls: list[dict[str, Any]] = []
        self.events: list[str] = []
        self.commands: list[list[str]] = []

    def which(self, name: str) -> str | None:
        if name in ("mingw32-make", "make"):
            return "/fake/bin/mingw32-make"
        linker_name = Path(name).name.lower()
        if name in ("ld", "ld.exe") or linker_name == "ld.exe":
            return "/fake/bin/ld.exe"
        if name in ("ld.lld", "ld.lld.exe") or linker_name == "ld.lld.exe":
            return "/fake/bin/ld.lld.exe"
        return f"/fake/bin/{name}.exe" if name in self.available else None

    def run(self, command: list[str], *, env: dict[str, str],
            cwd: Path = compiler_compare.ROOT) -> compiler_compare.Outcome:
        del env, cwd
        self.commands.append(list(command))
        name = Path(command[0]).name.lower()
        if "-print-prog-name=ld" in command:
            return compiler_compare.Outcome(0, "/fake/bin/ld.exe\n", 0.001)
        if "-dumpmachine" in command:
            return compiler_compare.Outcome(0, "x86_64-w64-mingw32\n", 0.001)
        if "--version" in command:
            return compiler_compare.Outcome(0, f"{name} fake version 1.0\nTarget: x86_64-w64-windows-gnu\n", 0.001)
        if "compiler-info" in command:
            assignments = {token.split("=", 1)[0]: token.split("=", 1)[1]
                           for token in command if "=" in token}
            cflags = assignments.get(
                "CFLAGS", "-O0 -fno-strict-aliasing -Isrc/rt -Isrc/core",
            )
            ldflags = assignments.get("LDFLAGS", "-lm")
            return compiler_compare.Outcome(
                0,
                f"CC={assignments.get('CC', 'fake')}\n"
                f"CFLAGS={cflags}\nGE_CFLAGS={assignments.get('GE_CFLAGS', '-O2')}\n"
                f"LDFLAGS={ldflags}\nLIBS=-lm\n"
                f"RUNTIME_OPT={assignments.get('RUNTIME_OPT', '-O0')}\n"
                f"RECOMP_OPT={assignments.get('RECOMP_OPT', '-O0')}\nRECOMP_FLAGS=-O0\n"
                "CODEGEN_BACKEND=c\nCODEGEN_USER_ARGS=\nCOSIM_CODEGEN_ARGS=--stack-census\n"
                "SDL3_DIR=C:/msys64/ucrt64\n",
                0.001,
            )
        if Path(command[0]).name.lower().startswith("mingw32-make"):
            matches = [(name, target) for name, target in compiler_compare.GATE_CHAIN if target in command]
            if matches:
                name, _target = matches[0]
                self.gate_calls.append(name)
                self.events.append(f"gate:{name}")
                if name == self.failing_gate:
                    return compiler_compare.Outcome(1, f"FIRST ERROR: {name} semantic mismatch\n", 0.002)
                return compiler_compare.Outcome(0, f"{name}: PASS\n", 0.002)
            return compiler_compare.Outcome(0, "no-op\n", 0.001)
        return compiler_compare.Outcome(0, "", 0.001)

    def trials(self, compiler: str, linker: str, python: str, settings: dict[str, str],
               build_root: Path, repeats: int, *, env: dict[str, str]) -> list[dict[str, Any]]:
        del python, settings, env
        self.events.append("compile-measurements")
        self.measurement_calls.append((compiler, build_root))
        return [
            {
                "trial": index,
                "generated_c_compile_wall_seconds": 2.0 + index,
                "peak_working_set_bytes": 20_000_000 + index,
                "link_wall_seconds": 0.5 + index / 10,
                "object_bytes": 1000,
                "executable_bytes": 4000,
                "semantic_sha256": self.semantic_hash(compiler, index),
                "generated_c_commands": [{"compiler": compiler, "argv": ["-O0", "-c", "fixture_recomp_0.c"]}],
                "link_commands": [{"compiler": compiler, "argv": ["-O0", "-o", "fixture.exe"]}],
            }
            for index in range(1, repeats + 1)
        ]

    def workloads(self, compiler_path: str, make: str, python: str, settings: dict[str, str],
                  perf_dir: Path, build_prefix: Path, *,
                  env: dict[str, str], repeats: int = 3) -> dict[str, Any]:
        del make, python, env
        self.events.append("runtime-workloads")
        self.workload_calls.append({
            "compiler_path": compiler_path,
            "linker": settings["LINKER_SELECTION"],
            "build_prefix": build_prefix,
            "perf_dir": perf_dir,
            "cc": compiler_path,
            "ldflags": settings["LDFLAGS"],
        })
        return {
            "status": self.workload_status,
            "detail": "fake workload detail" if self.workload_status != compiler_compare.GATE_PASS else None,
            "workloads": [{
                "name": "audio", "targets": ["audio-selftest"],
                "status": self.workload_status, "duration_s": 1.25,
                "summary": "build/perf/audio/perf.json", "output": "fake workload output",
                "samples": [{"result_sha256": "a" * 64, "cpu_s": None, "wall_s": 0.01,
                             "aot_instruction_count": None, "interpreter_instructions": 0}] * repeats,
            }],
        }


class CompilerCompareTests(unittest.TestCase):
    def test_the_module_runs_as_a_script(self) -> None:
        # ``python tools/test_compiler_compare.py`` puts only tools/ on the path;
        # its imports still resolve.
        with tempfile.TemporaryDirectory() as cwd:
            run = subprocess.run([sys.executable, "-E", str(Path(__file__).resolve()), "-h"],
                                 cwd=cwd, capture_output=True, text=True, check=False,
                                 timeout=120)
        self.assertEqual(run.returncode, 0, run.stderr)

    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.output = Path(self.temp.name) / "out"
        self.actual_workload_measurements = compiler_compare._workload_measurements
        self.actual_generated_runtime = compiler_compare._generated_runtime
        self.fake = FakeToolchain()
        patches: list[Any] = [
            mock.patch.object(compiler_compare.shutil, "which", self.fake.which),
            mock.patch.object(compiler_compare, "_run", self.fake.run),
            mock.patch.object(compiler_compare, "_measurement_trials", self.fake.trials),
            mock.patch.object(compiler_compare, "_workload_measurements", self.fake.workloads),
            mock.patch.object(compiler_compare, "_generated_runtime", return_value={
                "clock": "cpu",
                "seconds": {name: {"min": 1.0, "median": 2.0, "max": 3.0}
                            for name in compiler_compare.RUNTIME_CALLS},
            }),
        ]
        for patch in patches:
            patch.start()
            self.addCleanup(patch.stop)

    def compare(self, *, compilers: list[str] | None = None,
                linkers: list[str] | None = None) -> dict[str, Any]:
        return compiler_compare.compare(
            compilers or ["gcc"], linkers or ["default"], make="mingw32-make",
            python=sys.executable, output=self.output, repeats=3,
        )

    def test_settings_parser_keeps_exact_effective_flag_lines(self) -> None:
        parsed = compiler_compare._parse_settings(
            "build-profile bookkeeping\nCC=clang\nCFLAGS=-O0 -fno-fast-math\n"
            "LDFLAGS=-fuse-ld=lld\nCODEGEN_USER_ARGS=--omit-aot=0x08800000\n"
        )
        self.assertEqual(parsed["CC"], "clang")
        self.assertEqual(parsed["CFLAGS"], "-O0 -fno-fast-math")
        self.assertEqual(parsed["LDFLAGS"], "-fuse-ld=lld")
        self.assertEqual(parsed["CODEGEN_USER_ARGS"], "--omit-aot=0x08800000")

    def test_windows_make_paths_use_forward_slashes(self) -> None:
        self.assertEqual(
            compiler_compare._make_path(r"C:\msys64\ucrt64\bin\mingw32-make.exe"),
            "C:/msys64/ucrt64/bin/mingw32-make.exe",
        )
        self.assertEqual(
            compiler_compare._make_build_path(compiler_compare.ROOT / "build" / "cc317"),
            "build/cc317",
        )

    def test_first_error_prefers_compiler_and_source_owned_failure_lines(self) -> None:
        linker = "ld.exe: cannot find generated_fixture.o: No such file or directory\ncollect2.exe: error: ld returned 1"
        smoke = "PRODUCTION_SMOKE_VERIFY status=FAIL: link map omitted object\nmake: *** Error 1"
        self.assertEqual(compiler_compare._first_error(linker), linker.splitlines()[0])
        self.assertEqual(compiler_compare._first_error(smoke), smoke.splitlines()[0])

    def test_first_error_ignores_clay_error_fixture_output(self) -> None:
        output = (
            "Clay error 1\n"
            "ld.lld: error: undefined symbol: sr_ge_vram_read_prepare\n"
            "mingw32-make: *** [mk/selftests.mk:73: profiler-selftest] Error 1\n"
        )
        self.assertEqual(
            compiler_compare._first_error(output),
            "ld.lld: error: undefined symbol: sr_ge_vram_read_prepare",
        )

    def test_fast_math_and_reassociation_are_rejected(self) -> None:
        for flag in compiler_compare.FORBIDDEN_FP_FLAGS:
            with self.subTest(flag=flag), self.assertRaises(compiler_compare.CompareError):
                compiler_compare._fp_flags_ok({"CFLAGS": f"-O2 {flag}"})

    def test_ucrt_linker_may_live_in_the_target_specific_toolchain_subtree(self) -> None:
        compiler_compare._check_ucrt_paths(
            "C:/msys64/ucrt64/bin/gcc.exe",
            "C:/msys64/ucrt64/x86_64-w64-mingw32/bin/ld.exe",
            {"SDL3_PROVIDER": "msys2_ucrt64", "SDL3_DIR": "C:/msys64/ucrt64"},
        )

    def test_gcc_only_macro_tracking_flag_is_removed_for_controlled_comparison(self) -> None:
        flags = compiler_compare._comparison_recomp_flags(
            "-O0 -w -fno-strict-aliasing -ftrack-macro-expansion=0 "
            "-DSR_FLIGHT_RECORDER_LINKED",
        )
        self.assertNotIn(compiler_compare.GCC_ONLY_TRACKING_FLAG, flags)
        self.assertIn("-fno-strict-aliasing", flags)

    def test_optimization_level_is_pinned_after_existing_make_flags(self) -> None:
        flags = compiler_compare._set_optimization_level("-O2 -Wall -fno-strict-aliasing", "-O0")
        self.assertEqual(flags, "-Wall -fno-strict-aliasing -O0")

    def test_package_optimization_reaches_the_gates_and_the_report(self) -> None:
        # An Android package compiles generated C with Clang and a PC package with GCC, both at
        # these levels, so the veto has to run there and not only at -O0.
        report = compiler_compare.compare(
            ["clang"], ["default"], make="mingw32-make", python=sys.executable,
            output=self.output, repeats=3, optimization="package",
        )
        runtime_opt, recomp_opt = (compiler_compare.PACKAGE_RUNTIME_OPT, compiler_compare.PACKAGE_RECOMP_OPT)
        self.assertNotEqual((runtime_opt, recomp_opt), ("-O0", "-O0"))
        info = [command for command in self.fake.commands if "compiler-info" in command]
        self.assertEqual(len(info), 2)
        for command in info:
            self.assertIn(f"RUNTIME_OPT={runtime_opt}", command)
            self.assertIn(f"RECOMP_OPT={recomp_opt}", command)
        # CFLAGS and RECOMP_FLAGS carry the levels too, so only the command shows that Make has them.
        for name, target in compiler_compare.GATE_CHAIN:
            with self.subTest(gate=name):
                gates = [command for command in self.fake.commands if command[-1] == target]
                self.assertTrue(gates)
                for command in gates:
                    self.assertIn(f"RUNTIME_OPT={runtime_opt}", command)
                    self.assertIn(f"RECOMP_OPT={recomp_opt}", command)
        flags = dict(token.split("=", 1) for token in info[1] if "=" in token)
        self.assertEqual([word for word in flags["CFLAGS"].split() if word.startswith("-O")], [runtime_opt])
        self.assertEqual([word for word in flags["RECOMP_FLAGS"].split() if word.startswith("-O")], [recomp_opt])
        self.assertEqual(report["optimization"], "package")
        self.assertIn(f"Optimization: package (runtime {runtime_opt}, generated code {recomp_opt}).",
                      compiler_compare.render_markdown(report))
        self.assertEqual(self.compare()["optimization"], "direct")

    def test_generated_code_is_timed_in_the_executable_the_verify_gate_checked(self) -> None:
        self.assertIn("verify-selftest", compiler_compare.GATE_ORDER)
        veto = self.output / "veto"
        (veto / "verify" / "fixture").mkdir(parents=True)
        (veto / "verify" / "fixture" / "cases.json").write_text(json.dumps({
            "base": 0x08A00000,
            "functions": {name: 0x08A00100 + index * 16
                          for index, name in enumerate(compiler_compare.RUNTIME_CALLS)},
        }), encoding="utf-8")
        clock = iter(range(1000))
        with mock.patch.object(compiler_compare, "_child_cpu_seconds", side_effect=lambda: next(clock)):
            measured = self.actual_generated_runtime(veto, 3, env={})
        self.assertEqual(measured["clock"], "cpu")
        self.assertEqual(measured["seconds"]["drive"], {"min": 1, "median": 1, "max": 1})
        runs = [command for command in self.fake.commands if command[0].endswith("verify_harness.exe")]
        self.assertEqual(len(runs), 3 * len(compiler_compare.RUNTIME_CALLS))
        self.assertEqual(runs[0][1:3], ["--call", "8a00100:1:0x2000000"])
        with mock.patch.object(compiler_compare, "_child_cpu_seconds", return_value=None):
            self.assertEqual(self.actual_generated_runtime(veto, 3, env={})["clock"], "wall")
        with mock.patch.object(compiler_compare, "_run",
                               return_value=compiler_compare.Outcome(1, "INTERP_REJECT", 0.1)), \
                self.assertRaisesRegex(compiler_compare.CompareError, "INTERP_REJECT"):
            self.actual_generated_runtime(veto, 3, env={})
        self.assertIn("| gcc/default | cpu | 1.00/2.00/3.00 |",
                      compiler_compare.render_markdown(self.compare()))

    def test_veto_jobs_reach_the_gates_and_each_gate_is_named_as_it_ends(self) -> None:
        self.fake.failing_gate = "cosim-selftest"
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            report = compiler_compare.compare(
                ["gcc"], ["default"], make="mingw32-make", python=sys.executable,
                output=self.output, repeats=3, veto_jobs=2,
            )
        gates = [command for command in self.fake.commands
                 if any(target in command for _name, target in compiler_compare.GATE_CHAIN)]
        self.assertEqual(len(gates), 4)
        for command in gates:
            self.assertIn("-j2", command)
        self.assertEqual(report["veto_jobs"], 2)
        self.assertEqual(stderr.getvalue().splitlines()[-2:],
                         ["gcc.exe/default display-smoke: PASS", "gcc.exe/default cosim-selftest: FAIL"])

    def test_every_build_of_a_row_shares_the_fonts_its_first_gate_made(self) -> None:
        self.compare()
        gates = [command for command in self.fake.commands
                 if any(target in command for _name, target in compiler_compare.GATE_CHAIN)]
        fonts = {token for command in gates for token in command
                 if token.startswith("PROJECT_FONT_GENERATED_DIR=")}
        self.assertEqual(len(gates), len(compiler_compare.GATE_CHAIN))
        self.assertEqual(len(fonts), 1)
        self.assertTrue(fonts.pop().endswith("gcc/default/project-font"))

    def test_veto_precedes_every_measurement_and_runs_required_tests(self) -> None:
        report = self.compare()
        entry = report["toolchains"][0]
        self.assertEqual(entry["status"], compiler_compare.STATUS_MEASURED)
        self.assertEqual(self.fake.gate_calls, [name for name, _ in compiler_compare.GATE_CHAIN])
        self.assertEqual(len(self.fake.measurement_calls), 1)
        self.assertEqual(len(self.fake.workload_calls), 1)
        self.assertEqual(self.fake.events[-2:], ["compile-measurements", "runtime-workloads"])
        self.assertEqual(entry["veto"]["status"], "PASS")
        self.assertEqual(entry["measurements"]["repeats"], 3)
        self.assertEqual(entry["measurements"]["workloads_status"], compiler_compare.GATE_PASS)
        self.assertEqual(entry["build_settings"]["CONTROL_FLAGS"], " ".join(compiler_compare.CONTROL_FLAGS))
        self.assertIn("fake version", entry["compiler_version"])
        self.assertIn("fake version", entry["linker_version"])
        self.assertEqual(entry["compiler_target"], "x86_64-w64-mingw32")

    def test_failed_veto_stops_at_first_error_and_publishes_no_measurement(self) -> None:
        self.fake.failing_gate = "display-smoke"
        report = self.compare()
        entry = report["toolchains"][0]
        self.assertEqual(entry["status"], compiler_compare.STATUS_FAILED_VETO)
        self.assertEqual(entry["veto"]["failed_gate"], "display-smoke")
        self.assertIn("FIRST ERROR", entry["veto"]["gates"][-1]["output"])
        self.assertIn("FIRST ERROR", entry["veto"]["gates"][-1]["first_error"])
        self.assertIsNone(entry["measurements"])
        self.assertEqual(compiler_compare._timing_keys(entry), [])
        self.assertEqual(self.fake.measurement_calls, [])
        self.assertEqual(self.fake.workload_calls, [])
        self.assertEqual(len(self.fake.gate_calls), 3)

    def test_runtime_matrix_uses_each_toolchain_and_its_own_build_prefix(self) -> None:
        report = self.compare(compilers=["gcc", "clang"], linkers=["default", "lld"])
        self.assertEqual(len(self.fake.workload_calls), 4)
        prefixes = [call["build_prefix"] for call in self.fake.workload_calls]
        self.assertEqual(len(set(prefixes)), 4)
        for call in self.fake.workload_calls:
            self.assertEqual(call["cc"], call["compiler_path"])
            self.assertEqual(
                "-fuse-ld=lld" in call["ldflags"], call["linker"] == "lld",
            )
        self.assertEqual([entry["status"] for entry in report["toolchains"]],
                         [compiler_compare.STATUS_MEASURED] * 4)

    def test_runtime_workload_commands_use_each_rows_build_root(self) -> None:
        commands: list[list[str]] = []

        def capture(command: list[str], *, env: dict[str, str],
                    cwd: Path = compiler_compare.ROOT) -> compiler_compare.Outcome:
            del env, cwd
            commands.append(list(command))
            output = Path(command[command.index("--output") + 1])
            (output / "benchmark.json").write_text(json.dumps({
                "schema": compiler_compare.PERF_SCHEMA,
                "runs": [{
                    "name": "audio", "targets": ["audio-selftest"],
                    "status": compiler_compare.GATE_PASS, "duration_s": 1.0,
                    "summary": None,
                }],
            }), encoding="utf-8")
            return compiler_compare.Outcome(0, "", 0.001)

        rows = [(compiler, linker) for compiler in ("gcc", "clang")
                for linker in ("default", "lld")]
        row_prefixes = [self.output / "rows" / compiler / linker for compiler, linker in rows]
        settings = {
            "CFLAGS": "-O0 -fno-fast-math -fno-associative-math",
            "GE_CFLAGS": "",
            "RECOMP_FLAGS": "-O0 -fno-fast-math -fno-associative-math",
            "LIBS": "-lm",
            "SDL3_DIR": "C:/msys64/ucrt64",
        }
        with mock.patch.object(compiler_compare, "_run", side_effect=capture):
            for (compiler, linker), build_prefix in zip(rows, row_prefixes, strict=True):
                row_settings = {
                    **settings,
                    "LDFLAGS": "-fuse-ld=lld" if linker == "lld" else "",
                    "RECOMP_CC_IS_CLANG_OVERRIDE": "clang" if compiler == "clang" else "",
                }
                self.actual_workload_measurements(
                    f"/fake/bin/{compiler}.exe", "/fake/bin/mingw32-make.exe", sys.executable,
                    row_settings, build_prefix / "perf", build_prefix, env={},
                )

        self.assertEqual(len(commands), len(rows))
        for command, build_prefix in zip(commands, row_prefixes, strict=True):
            make_args = [command[index + 1] for index, token in enumerate(command[:-1])
                         if token == "--make-arg"]
            expected = f"BUILD_ROOT={compiler_compare._make_build_path(build_prefix)}"
            self.assertIn(expected, make_args)
            self.assertEqual([item for item in make_args if item.startswith("BUILD_ROOT=")], [expected])

    def test_failed_runtime_matrix_is_retained_after_the_veto(self) -> None:
        self.fake.workload_status = compiler_compare.GATE_FAIL
        report = self.compare()
        entry = report["toolchains"][0]
        self.assertEqual(entry["status"], compiler_compare.STATUS_WORKLOAD_FAILED)
        self.assertEqual(entry["measurements"]["workloads_status"], compiler_compare.GATE_FAIL)
        self.assertIn("fake workload detail", entry["measurements"]["workloads_detail"])
        self.assertIn("fake workload output", entry["measurements"]["workloads"][0]["output"])
        compiler_compare.validate_report(report)

    def test_skipped_runtime_workload_is_never_reported_as_measured(self) -> None:
        self.fake.workload_status = compiler_compare.GATE_SKIP
        report = self.compare()
        entry = report["toolchains"][0]
        self.assertEqual(entry["status"], compiler_compare.STATUS_WORKLOAD_FAILED)
        self.assertEqual(entry["measurements"]["workloads_status"], compiler_compare.GATE_SKIP)
        compiler_compare.validate_report(report)

    def test_veto_gate_order_includes_native_vfpu_and_exception_paths(self) -> None:
        self.assertEqual(compiler_compare.GATE_ORDER, (
            "production-smoke", "production-smoke-gap", "display-smoke", "cosim-selftest",
            "cosim-mutants", "native-core-tests", "vfpu-interp-selftest", "fp-convert-selftest",
            "cpu-lle-selftest", "stale-code-selftest", "dispatch-selftest", "form-sweep-selftest",
            "verify-selftest",
        ))
        self.assertIn(("cosim-selftest", "cosim-selftest"), compiler_compare.GATE_CHAIN)
        self.assertIn(("display-smoke", "display-smoke-run"), compiler_compare.GATE_CHAIN)
        self.assertIn(("native-core-tests", "native-core-tests"), compiler_compare.GATE_CHAIN)
        self.assertIn(("vfpu-interp-selftest", "vfpu-interp-selftest"), compiler_compare.GATE_CHAIN)
        self.assertIn(("cpu-lle-selftest", "cpu-lle-selftest"), compiler_compare.GATE_CHAIN)

    def test_default_and_lld_are_distinct_toolchain_rows(self) -> None:
        report = self.compare(linkers=["default", "lld"])
        self.assertEqual([entry["name"] for entry in report["toolchains"]],
                         ["gcc/default", "gcc/lld"])
        self.assertEqual([entry["linker_selection"] for entry in report["toolchains"]],
                         ["default", "lld"])
        lld_settings = report["toolchains"][1]["build_settings"]
        self.assertIn("-fuse-ld=lld", lld_settings["LDFLAGS"])

    def test_hashes_are_compared_across_compiler_rows(self) -> None:
        report = self.compare(compilers=["gcc", "clang"])
        self.assertEqual(report["semantic_hash_comparison"]["status"], "MATCH")
        clang_settings = report["toolchains"][1]["build_settings"]
        self.assertEqual(clang_settings["RECOMP_CC_IS_CLANG_OVERRIDE"], "clang")

    def test_hashes_that_differ_across_compiler_rows_are_reported_different(self) -> None:
        self.fake.semantic_hash = lambda compiler, _index: (
            "c" * 64 if "clang" in compiler else "a" * 64)
        report = self.compare(compilers=["gcc", "clang"])
        comparison = report["semantic_hash_comparison"]
        self.assertEqual(comparison["status"], "DIFFERENT")
        self.assertEqual(sorted(comparison["sha256_by_toolchain"].values()), ["a" * 64, "c" * 64])

    def test_a_row_without_measurements_makes_the_comparison_incomplete(self) -> None:
        self.fake.available = ("gcc",)
        report = self.compare(compilers=["gcc", "clang"])
        statuses = [entry["status"] for entry in report["toolchains"]]
        self.assertEqual(statuses, [compiler_compare.STATUS_MEASURED,
                                    compiler_compare.STATUS_NOT_AVAILABLE])
        self.assertEqual(report["semantic_hash_comparison"]["status"], "INCOMPLETE")

    def test_a_row_with_unstable_hashes_makes_the_comparison_unstable(self) -> None:
        self.fake.semantic_hash = lambda compiler, index: (
            f"{index:064x}" if "clang" in compiler else "a" * 64)
        report = self.compare(compilers=["gcc", "clang"])
        self.assertEqual(report["semantic_hash_comparison"]["status"], "UNSTABLE")

    def test_minimum_median_and_hash_stability_are_reported(self) -> None:
        report = self.compare()
        summary = report["toolchains"][0]["measurements"]["summary"]
        self.assertEqual(summary["generated_c_compile_wall_seconds"]["min"], 3.0)
        self.assertEqual(summary["generated_c_compile_wall_seconds"]["median"], 4.0)
        self.assertEqual(summary["semantic_sha256"], "a" * 64)
        self.assertTrue(summary["semantic_hash_stable"])

    def test_v3_report_keeps_runtime_workload_results_in_its_shape(self) -> None:
        report = self.compare()
        self.assertEqual(report["schema"], "nakagawa-compiler-compare-v3")
        self.assertIs(report["public_source_owned"], True)
        settings = report["toolchains"][0]["build_settings"]
        self.assertEqual(settings["CC"], "/fake/bin/gcc.exe")
        self.assertNotIn("build_profile.py", json.dumps(settings))
        measurements = report["toolchains"][0]["measurements"]
        self.assertEqual(sorted(measurements), [
            "generated_runtime", "repeats", "summary", "trials",
            "workloads", "workloads_detail", "workloads_status",
        ])
        self.assertEqual(measurements["workloads"][0]["name"], "audio")

    def test_report_shape_is_deterministic_across_runs(self) -> None:
        def shape(value):
            if isinstance(value, dict):
                return {key: shape(child) for key, child in sorted(value.items())}
            if isinstance(value, list):
                return [shape(child) for child in value]
            return type(value).__name__

        first = shape(self.compare())
        second = shape(self.compare())
        self.assertEqual(first, second)

    def test_report_validator_rejects_foreign_schema_unknown_and_out_of_order_gates(self) -> None:
        self.fake.failing_gate = "display-smoke"
        report = self.compare()
        gates = report["toolchains"][0]["veto"]["gates"]
        original_name = gates[0]["name"]
        gates.reverse()
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.validate_report(report)
        gates.reverse()
        gates[0]["name"] = "not-a-veto-gate"
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.validate_report(report)
        gates[0]["name"] = original_name
        report["toolchains"][0]["veto"]["failed_gate"] = "production-smoke"
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.validate_report(report)
        report["toolchains"][0]["veto"]["failed_gate"] = gates[-1]["name"]
        report["schema"] = "foreign-schema"
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.validate_report(report)

    def test_measured_report_requires_every_veto_gate_to_pass(self) -> None:
        report = self.compare()
        veto = report["toolchains"][0]["veto"]
        veto["gates"] = veto["gates"][:1]
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.render_markdown(report)

        report = self.compare()
        report["toolchains"][0]["veto"]["gates"][2]["status"] = compiler_compare.GATE_FAIL
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.validate_report(report)

    def test_report_validator_rejects_timing_under_unavailable_compiler(self) -> None:
        self.fake.available = ()
        report = self.compare(compilers=["clang"])
        report["toolchains"][0]["duration_s"] = 1.0
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.validate_report(report)

    def test_report_validator_rejects_missing_measurements_and_unavailable_veto(self) -> None:
        report = self.compare()
        measured = report["toolchains"][0]
        measured["measurements"] = None
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.validate_report(report)

        report = self.compare()
        unavailable = report["toolchains"][0]
        unavailable["status"] = compiler_compare.STATUS_NOT_AVAILABLE
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.validate_report(report)

    def test_missing_compiler_is_not_available_and_never_measured(self) -> None:
        self.fake.available = ("gcc",)
        report = self.compare(compilers=["clang"])
        entry = report["toolchains"][0]
        self.assertEqual(entry["status"], compiler_compare.STATUS_NOT_AVAILABLE)
        self.assertIsNone(entry["measurements"])
        self.assertEqual(self.fake.measurement_calls, [])

    def test_missing_compiler_can_be_reported_beside_a_measured_pair(self) -> None:
        report = self.compare(compilers=["gcc", "missing"])
        statuses = {entry["name"]: entry["status"] for entry in report["toolchains"]}
        self.assertEqual(statuses, {
            "gcc/default": compiler_compare.STATUS_MEASURED,
            "missing/default": compiler_compare.STATUS_NOT_AVAILABLE,
        })
        self.assertFalse(any("CC=missing" in command for command in self.fake.commands))

    def test_missing_make_is_an_error_and_never_a_measurement(self) -> None:
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.compare(["gcc"], ["default"], make="missing-make",
                                     python=sys.executable, output=self.output)
        self.assertEqual(self.fake.gate_calls, [])
        self.assertEqual(self.fake.measurement_calls, [])

    def test_report_validator_rejects_timing_leaked_under_failed_veto(self) -> None:
        self.fake.failing_gate = "cosim-selftest"
        report = self.compare()
        entry = report["toolchains"][0]
        entry["generated_c_compile_wall_seconds"] = 1.0
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.validate_report(report)

    def test_report_markdown_has_summary_table_and_no_timing_for_failure(self) -> None:
        self.fake.failing_gate = "cosim-selftest"
        report = self.compare()
        rendered = compiler_compare.render_markdown(report)
        self.assertIn("| Compiler | Linker | Veto |", rendered)
        self.assertIn("FAILED_VETO", rendered)
        self.assertIn("cosim-selftest", rendered)
        self.assertIn("| — | — | — | — | — | — | — |", rendered)

    def test_main_writes_json_and_markdown_report_files(self) -> None:
        with mock.patch("sys.stdout", io.StringIO()):
            result = compiler_compare.main([
                "--compilers", "gcc", "--linkers", "default",
                "--make", "mingw32-make", "--python", sys.executable,
                "--repeats", "3", "--output", str(self.output),
            ])
        self.assertEqual(result, 0)
        report = json.loads((self.output / "compiler_compare.json").read_text(encoding="utf-8"))
        self.assertEqual(report["schema"], compiler_compare.SCHEMA)
        markdown = (self.output / "compiler_compare.md").read_text(encoding="utf-8")
        self.assertIn("Semantic SHA-256", markdown)

    def test_main_redacts_host_paths_from_json_and_stdout(self) -> None:
        report = self.compare()
        # Joined at run time, so this file itself carries no user-profile path.
        profile = "\\".join(("C:", "Users", "AuditFixture", "AppData", "Local"))
        private_path = profile + "\\toolchain\\gcc.exe"
        report["host_tools"]["python_path"] = private_path
        entry = report["toolchains"][0]
        entry["compiler_path"] = private_path
        entry["build_root"] = profile + "\\build"
        entry["veto"]["gates"][0]["command"] = ["make", f"BUILD_ROOT={entry['build_root']}"]
        entry["veto"]["gates"][0]["output"] = "open /PSP_GAME/USRDIR/a.bin ok"
        output = io.StringIO()
        with mock.patch.object(compiler_compare, "compare", return_value=report), \
                mock.patch("sys.stdout", output):
            result = compiler_compare.main([
                "--compilers", "gcc", "--linkers", "default", "--make", "mingw32-make",
                "--python", sys.executable, "--repeats", "3", "--output", str(self.output),
            ])
        self.assertEqual(result, 0)
        serialized = (self.output / "compiler_compare.json").read_text(encoding="utf-8")
        self.assertNotIn("AuditFixture", serialized, "JSON output must redact local path components")
        self.assertNotIn("AuditFixture", output.getvalue(), "stdout must redact local path components")
        self.assertIn("<HOST_PATH>", serialized)
        self.assertIn("<HOST_PATH>", output.getvalue())
        self.assertIn("/PSP_GAME/USRDIR/a.bin", serialized)

    def run_main(self, compilers: str = "gcc") -> int:
        with mock.patch("sys.stdout", io.StringIO()):
            return compiler_compare.main([
                "--compilers", compilers, "--linkers", "default",
                "--make", "mingw32-make", "--python", sys.executable,
                "--repeats", "3", "--output", str(self.output),
            ])

    def test_unstable_semantic_hash_across_repeats_fails_the_run(self) -> None:
        """F-cb9cb21f: three repeats with three hashes are MEASURED_HASH_UNSTABLE and exit 1."""
        self.fake.semantic_hash = lambda _compiler, index: f"{index:064x}"
        result = self.run_main()
        self.assertEqual(result, 1)
        report = json.loads((self.output / "compiler_compare.json").read_text(encoding="utf-8"))
        entry = report["toolchains"][0]
        self.assertEqual(entry["status"], compiler_compare.STATUS_MEASURED_HASH_UNSTABLE)
        self.assertFalse(entry["measurements"]["summary"]["semantic_hash_stable"])
        self.assertEqual(report["summary"][compiler_compare.STATUS_MEASURED_HASH_UNSTABLE], ["gcc/default"])
        self.assertEqual(report["summary"][compiler_compare.STATUS_MEASURED], [])
        self.assertEqual(report["semantic_hash_comparison"]["status"], "UNSTABLE")
        markdown = (self.output / "compiler_compare.md").read_text(encoding="utf-8")
        row = next(line for line in markdown.splitlines() if line.startswith("| gcc | default |"))
        # The measurements stay visible; the row names its status and the unstable hash.
        self.assertIn("MEASURED_HASH_UNSTABLE", row)
        self.assertIn("| UNSTABLE |", row)
        self.assertIn(" s |", row)

    def test_semantic_hashes_that_differ_across_toolchains_fail_the_run(self) -> None:
        """F-cb9cb21f: stable rows whose hashes differ are each MEASURED, but the run exits 1."""
        self.fake.semantic_hash = lambda compiler, _index: (
            "c" * 64 if "clang" in compiler else "a" * 64)
        result = self.run_main("gcc,clang")
        self.assertEqual(result, 1)
        report = json.loads((self.output / "compiler_compare.json").read_text(encoding="utf-8"))
        self.assertEqual([entry["status"] for entry in report["toolchains"]],
                         [compiler_compare.STATUS_MEASURED] * 2)
        self.assertEqual(report["semantic_hash_comparison"]["status"], "DIFFERENT")

    def test_matching_stable_hashes_across_toolchains_pass_the_run(self) -> None:
        self.assertEqual(self.run_main("gcc,clang"), 0)

    def test_workload_result_or_instruction_count_difference_fails_the_run(self) -> None:
        for field, value in (("result_sha256", "b" * 64), ("aot_instruction_count", 0),
                             ("interpreter_instructions", 1)):
            def workloads(*args, field=field, value=value, **kwargs):
                result = self.fake.workloads(*args, **kwargs)
                if "clang" in args[0]:
                    for sample in result["workloads"][0]["samples"]:
                        sample[field] = value
                return result

            with self.subTest(field=field), mock.patch.object(compiler_compare, "_workload_measurements", workloads):
                self.assertEqual(self.run_main("gcc,clang"), 1)
                report = json.loads((self.output / "compiler_compare.json").read_text())
                self.assertEqual(report["semantic_hash_comparison"]["status"], "DIFFERENT")

    def test_report_validator_ties_the_measured_status_to_hash_stability(self) -> None:
        report = self.compare()
        report["toolchains"][0]["measurements"]["summary"]["semantic_hash_stable"] = False
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.validate_report(report)
        self.fake.semantic_hash = lambda _compiler, index: f"{index:064x}"
        report = self.compare()
        report["toolchains"][0]["measurements"]["summary"]["semantic_hash_stable"] = True
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare.validate_report(report)

    def test_main_writes_veto_report_and_returns_failure(self) -> None:
        self.fake.failing_gate = "cosim-selftest"
        with mock.patch("sys.stdout", io.StringIO()):
            result = compiler_compare.main([
                "--compilers", "gcc", "--linkers", "default",
                "--make", "mingw32-make", "--python", sys.executable,
                "--repeats", "3", "--output", str(self.output),
            ])
        self.assertEqual(result, 1)
        report = json.loads((self.output / "compiler_compare.json").read_text(encoding="utf-8"))
        self.assertEqual(report["summary"][compiler_compare.STATUS_FAILED_VETO], ["gcc/default"])

    def test_main_returns_named_failure_when_requested_compiler_is_missing(self) -> None:
        self.fake.available = ("gcc",)
        output = io.StringIO()
        with mock.patch("sys.stdout", output):
            result = compiler_compare.main([
                "--compilers", "gcc,clang", "--linkers", "default",
                "--make", "mingw32-make", "--python", sys.executable,
                "--repeats", "3", "--output", str(self.output),
            ])
        self.assertNotEqual(result, 0)
        self.assertIn('"name": "clang/default"', output.getvalue())
        self.assertIn('"reason": "compiler not found: clang"', output.getvalue())

    def test_main_missing_make_returns_two_without_a_report(self) -> None:
        original_which = self.fake.which

        def missing_make(name: str) -> str | None:
            return None if name == "mingw32-make" else original_which(name)

        with mock.patch.object(compiler_compare.shutil, "which", side_effect=missing_make), \
                mock.patch("sys.stderr", io.StringIO()):
            result = compiler_compare.main([
                "--compilers", "gcc", "--linkers", "default",
                "--make", "mingw32-make", "--python", sys.executable,
                "--repeats", "3", "--output", str(self.output),
            ])
        self.assertEqual(result, 2)
        self.assertFalse((self.output / "compiler_compare.json").exists())

    def test_report_reader_rejects_malformed_fake_compiler_output(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "events.jsonl"
            path.write_text("{not-json}\n", encoding="utf-8")
            with self.assertRaises(compiler_compare.CompareError):
                compiler_compare._read_events(path)

    def test_fake_compiler_events_parse_into_times_sizes_and_semantic_hash(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "fixture.o").write_bytes(b"o" * 11)
            (root / "fixture.exe").write_bytes(b"e" * 17)
            events = [
                {
                    "category": "compile", "generated_c": True, "duration_s": 0.25,
                    "peak_working_set_bytes": 12345, "compiler": "gcc",
                    "argv": ["-O0", "-c", "fixture_recomp_0.c"],
                },
                {
                    "category": "link", "generated_c": False, "duration_s": 0.10,
                    "peak_working_set_bytes": 23456, "compiler": "gcc",
                    "argv": ["-O0", "-o", "fixture.exe", "fixture.o"],
                },
            ]
            event_file = root / "compiler_events.jsonl"
            event_file.write_text(
                "\n".join(json.dumps(event) for event in events) + "\n", encoding="utf-8",
            )
            parsed = compiler_compare._read_events(event_file)
            summary = compiler_compare._trial_summary(parsed, root, [("cosim-selftest", "PASS\n")])
        self.assertEqual(summary["generated_c_compile_wall_seconds"], 0.25)
        self.assertEqual(summary["peak_working_set_bytes"], 12345)
        self.assertEqual(summary["link_wall_seconds"], 0.10)
        self.assertEqual(summary["object_bytes"], 11)
        self.assertEqual(summary["executable_bytes"], 17)
        self.assertEqual(len(summary["semantic_sha256"]), 64)
        self.assertEqual(summary["compiler_commands"][0]["argv"][0], "-O0")
        with self.assertRaises(compiler_compare.CompareError):
            compiler_compare._trial_summary(
                parsed, root, [("cosim-selftest", "PASS\n")], linker="lld",
            )

    def test_trial_without_an_executable_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            events = [
                {"category": "compile", "generated_c": True, "duration_s": 0.25,
                 "peak_working_set_bytes": 12345, "compiler": "gcc", "argv": ["-c", "x_recomp.c"]},
                {"category": "link", "generated_c": False, "duration_s": 0.10,
                 "peak_working_set_bytes": 23456, "compiler": "gcc", "argv": ["-o", "x.exe"]},
            ]
            with self.assertRaisesRegex(compiler_compare.CompareError, "produced no executable"):
                compiler_compare._trial_summary(events, root, [("production-smoke", "PASS\n")])

    def test_compiler_argument_parser_identifies_generated_c_and_link_commands(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            for source_name in ("fixture_recomp.c", "fixture_recomp_0.c"):
                source = root / source_name
                source.write_text("void fixture(void) {}\n", encoding="utf-8")
                category, generated = compiler_compare._classify_compiler_args(
                    ["-O0", "-c", str(source), "-o", str(root / (source.stem + ".o"))], root,
                )
                self.assertEqual((category, generated), ("compile", True), source_name)
            category, generated = compiler_compare._classify_compiler_args(
                ["-O0", "-o", str(root / "fixture.exe"), str(root / "fixture.o")], root,
            )
            self.assertEqual((category, generated), ("link", False))
            # A Linux program: no suffix, and its objects in a response file.
            self.assertEqual(compiler_compare._classify_compiler_args(
                ["-O2", "-o", str(root / "fixture"), f"@{root / 'link.rsp'}"], root), ("link", False))
            self.assertEqual(compiler_compare._classify_compiler_args(
                ["-E", str(root / "x.c"), "-o", str(root / "x.i")], root), ("other", False))

    def test_semantic_hash_normalizes_trial_build_roots(self) -> None:
        first = compiler_compare._semantic_digest([("display-smoke-run", "PASS: C:/root/a")],
                                                  Path("C:/root/a"))
        second = compiler_compare._semantic_digest([("display-smoke-run", "PASS: C:/root/b")],
                                                   Path("C:/root/b"))
        self.assertEqual(first, second)

    def test_semantic_hash_normalizes_relative_make_build_roots(self) -> None:
        first_root = compiler_compare.ROOT / "build" / "cc317" / "trial-1"
        second_root = compiler_compare.ROOT / "build" / "cc317" / "trial-2"
        first = compiler_compare._semantic_digest(
            [("production-smoke", "wrote build/cc317/trial-1/game.exe\nPASS\n")], first_root,
        )
        second = compiler_compare._semantic_digest(
            [("production-smoke", "wrote build/cc317/trial-2/game.exe\nPASS\n")], second_root,
        )
        self.assertEqual(first, second)

    def test_semantic_hash_normalizes_relative_windows_backslash_build_roots(self) -> None:
        first_root = compiler_compare.ROOT / "build" / "cc317" / "trial-1"
        second_root = compiler_compare.ROOT / "build" / "cc317" / "trial-2"
        first = compiler_compare._semantic_digest(
            [("production-smoke", r"build\cc317\trial-1\project-font\nkjpn.pgf 12 bytes" + "\n")],
            first_root,
        )
        second = compiler_compare._semantic_digest(
            [("production-smoke", r"build\cc317\trial-2\project-font\nkjpn.pgf 12 bytes" + "\n")],
            second_root,
        )
        self.assertEqual(first, second)

    def test_semantic_hash_ignores_host_addresses_and_timing_fields(self) -> None:
        first = "SR_HOST=0x00000277B35C4040 -> calling fn 00007FF763502801 aot_ms=111.519 encoder_write_ms=4242 status=PASS"
        second = "SR_HOST=0x000001A2B1B57040 -> calling fn 00007FF6BA002801 aot_ms=144.635 encoder_write_ms=4218 status=PASS"
        a = compiler_compare._semantic_digest([("production-smoke", first)], compiler_compare.ROOT / "build" / "a")
        b = compiler_compare._semantic_digest([("production-smoke", second)], compiler_compare.ROOT / "build" / "b")
        self.assertEqual(a, b)

    def _make_trial(self, root: Path, outputs: list[tuple[str, str]]) -> dict[str, Any]:
        root.mkdir(parents=True, exist_ok=True)
        (root / "fixture.o").write_bytes(b"o" * 11)
        (root / "fixture.exe").write_bytes(b"e" * 17)
        events = [
            {
                "category": "compile", "generated_c": True, "duration_s": 0.25,
                "peak_working_set_bytes": 12345, "compiler": "gcc",
                "argv": ["-O0", "-c", "fixture_recomp_0.c"],
            },
            {
                "category": "link", "generated_c": False, "duration_s": 0.10,
                "peak_working_set_bytes": 23456, "compiler": "gcc",
                "argv": ["-O0", "-o", "fixture.exe", "fixture.o"],
            },
        ]
        return cast(dict[str, Any], compiler_compare._trial_summary(events, root, outputs))

    def test_unstable_semantic_repeats_retain_raw_outputs_and_name_divergent_field(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp)
            raw_1 = "PASS header\nPERF host_time_ms=10.0 frame_us=16683 crc=0x1111\n"
            raw_2 = "PASS header\nPERF host_time_ms=14.2 frame_us=16699 crc=0x1111\n"
            trials = [
                self._make_trial(base / "trial-1", [("cosim-selftest", "PASS\n"), ("display-smoke-run", raw_1)]),
                self._make_trial(base / "trial-2", [("cosim-selftest", "PASS\n"), ("display-smoke-run", raw_2)]),
                self._make_trial(base / "trial-3", [("cosim-selftest", "PASS\n"), ("display-smoke-run", raw_1)]),
            ]
            raw_file = base / "trial-2" / "semantic_outputs" / "display-smoke-run.raw.txt"
            self.assertTrue(raw_file.is_file(), f"missing retained raw output {raw_file}")
            self.assertEqual(raw_file.read_text(encoding="utf-8"), raw_2)

            summary = compiler_compare._measurement_summary(trials)
            self.assertFalse(summary["semantic_hash_stable"])
            self.assertIsNone(summary["semantic_sha256"])
            for trial in trials:
                self.assertNotIn("_semantic_outputs", trial)

            diff = summary.get("semantic_diff")
            assert isinstance(diff, dict)
            self.assertEqual(diff["target"], "display-smoke-run")
            self.assertEqual(diff["baseline_trial"], 1)
            self.assertEqual(diff["divergent_trial"], 2)
            self.assertEqual(diff["line_number"], 2)
            self.assertEqual(diff["fields"], ["frame_us"])
            self.assertIn("host_time_ms=10.0", diff["baseline_line"])
            self.assertIn("frame_us=16699", diff["divergent_line"])
            self.assertTrue(diff["unified_diff"])

            toolchains: list[dict[str, Any]] = [{
                "name": "gcc/default",
                "compiler": "gcc",
                "linker_selection": "default",
                # These repeats disagree, so the row is MEASURED_HASH_UNSTABLE (F-cb9cb21f).
                "status": compiler_compare.STATUS_MEASURED_HASH_UNSTABLE,
                "veto": {
                    "status": compiler_compare.GATE_PASS,
                    "failed_gate": None,
                    "gates": [{"name": g, "status": compiler_compare.GATE_PASS} for g in compiler_compare.GATE_ORDER],
                },
                "measurements": {
                    "repeats": 3,
                    "trials": trials,
                    "summary": summary,
                    "workloads_status": compiler_compare.GATE_PASS,
                    "workloads_detail": "ok",
                    "workloads": [],
                },
            }]
            report: dict[str, Any] = {
                "schema": compiler_compare.SCHEMA,
                "issue": compiler_compare.ISSUE,
                "generated_at_utc": "2026-11-15T00:00:00Z",
                "toolchains": toolchains,
            }
            report["semantic_hash_comparison"] = compiler_compare._semantic_hash_comparison(toolchains)
            markdown = compiler_compare.render_markdown(report)
            self.assertIn("display-smoke-run", markdown)
            self.assertIn("line 2", markdown)
            self.assertIn("frame_us", markdown)
            self.assertIn("host_time_ms=<HOST_TIME>", markdown)
            self.assertNotIn("host_time_ms=10.0", markdown)
            diff_text = compiler_compare._format_semantic_diff_text(diff)
            self.assertIn("fields: frame_us", diff_text)
            self.assertIn("frame_us=16699", diff_text)

    def _report_for_summary(self, summary: dict[str, Any], trials: list[dict[str, Any]]) -> dict[str, Any]:
        toolchains: list[dict[str, Any]] = [{
            "name": "gcc/default",
            "compiler": "gcc",
            "linker_selection": "default",
            # The status a run gives this summary: an unstable hash is MEASURED_HASH_UNSTABLE (F-cb9cb21f).
            "status": (compiler_compare.STATUS_MEASURED if summary["semantic_hash_stable"]
                       else compiler_compare.STATUS_MEASURED_HASH_UNSTABLE),
            "veto": {
                "status": compiler_compare.GATE_PASS,
                "failed_gate": None,
                "gates": [{"name": g, "status": compiler_compare.GATE_PASS} for g in compiler_compare.GATE_ORDER],
            },
            "measurements": {
                "repeats": len(trials),
                "trials": trials,
                "summary": summary,
                "workloads_status": compiler_compare.GATE_PASS,
                "workloads_detail": "ok",
                "workloads": [],
            },
        }]
        report: dict[str, Any] = {
            "schema": compiler_compare.SCHEMA,
            "issue": compiler_compare.ISSUE,
            "generated_at_utc": "2026-11-15T00:00:00Z",
            "toolchains": toolchains,
        }
        report["semantic_hash_comparison"] = compiler_compare._semantic_hash_comparison(toolchains)
        return report

    def test_stable_semantic_repeats_have_no_semantic_diff(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp)
            trials = [
                self._make_trial(base / f"trial-{i}", [("cosim-selftest", "PASS val=42\n")])
                for i in (1, 2, 3)
            ]
            summary = compiler_compare._measurement_summary(trials)
            self.assertTrue(summary["semantic_hash_stable"])
            self.assertIsNone(summary.get("semantic_diff"))

    def test_semantic_normaliser_and_markdown_redact_host_paths_and_addresses(self) -> None:
        win_temp_1 = "C:\\" + "Users\\" + "alice\\AppData\\Local\\" + "Temp\\nk_1111.csv"
        win_temp_2 = "C:\\" + "Users\\" + "alice\\AppData\\Local\\" + "Temp\\nk_2222.csv"
        posix_home = "/ho" + "me/alice/work/trace.log"
        posix_mac = "/Us" + "ers/alice/Library/Caches/out.bin"
        posix_tmp = "/tm" + "p/nk_stage.txt"
        posix_var_tmp = "/var/tm" + "p/nk_stage2.txt"
        wsl_path = "/mnt/c/" + "Users/alice/drop.csv"
        msys_path = "/c/" + "Users/alice/msys.csv"
        unc_path = "\\\\" + "fileserver\\share\\out.bin"
        raw_1 = (
            f"wrote {win_temp_1} {posix_home} {posix_mac} {posix_tmp} {posix_var_tmp} "
            f"{wsl_path} {msys_path} ~/local/file.txt {unc_path} "
            "D:\\other\\path.txt /opt/tools/bin/run "
            "ptr=0x00007FF763502801 addr=0x7fff1234abcd bare=00007FF6BA002801 "
            "guest=0x08804000 crc=0x1111 status=PASS\n"
        )
        raw_2 = (
            f"wrote {win_temp_2} {posix_home} {posix_mac} {posix_tmp} {posix_var_tmp} "
            f"{wsl_path} {msys_path} ~/local/file.txt {unc_path} "
            "D:\\other\\path.txt /opt/tools/bin/run "
            "ptr=0x00007FF6BA002801 addr=0x7ffe99990000 bare=000001A2B1B57040 "
            "guest=0x08804000 crc=0x1111 status=FAIL\n"
        )
        # Build-root, SR_HOST, and timing variation across repeats normalises to the same digest.
        digest_a = compiler_compare._semantic_digest(
            [("display-smoke-run", "build/a/out SR_HOST=0x00007FF763502801 host_time_ms=10.0\n")],
            compiler_compare.ROOT / "build" / "a",
        )
        digest_b = compiler_compare._semantic_digest(
            [("display-smoke-run", "build/b/out SR_HOST=0x00007FF6BA002801 host_time_ms=14.2\n")],
            compiler_compare.ROOT / "build" / "b",
        )
        self.assertEqual(digest_a, digest_b)

        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp)
            trials = [
                self._make_trial(base / "trial-1", [("display-smoke-run", raw_1)]),
                self._make_trial(base / "trial-2", [("display-smoke-run", raw_2)]),
                self._make_trial(base / "trial-3", [("display-smoke-run", raw_1)]),
            ]
            summary = compiler_compare._measurement_summary(trials)
            markdown = compiler_compare.render_markdown(self._report_for_summary(summary, trials))

        for secret in (
            "alice", "AppData", "nk_1111", "nk_2222", "trace.log", "out.bin",
            "nk_stage", "fileserver", "D:\\other", "/opt/tools", "7FF763502801",
            "7FF6BA002801", "7fff1234abcd", "7ffe99990000", "01A2B1B57040",
        ):
            self.assertNotIn(secret, markdown)
        self.assertIn("<HOST_PATH>", markdown)
        self.assertIn("<HOST_ADDR>", markdown)
        self.assertIn("guest=0x08804000", markdown)
        self.assertIn("crc=0x1111", markdown)
        diff = summary["semantic_diff"]
        assert isinstance(diff, dict)
        self.assertIn("status", diff["fields"])
        self.assertIn("unstable field(s):", markdown)
        self.assertIn("status", markdown)

        # Defense in depth: render_markdown itself redacts even if given an unredacted report.
        spaced_user = "C:\\" + "Users\\" + "Alice Smith\\AppData\\Local\\" + "Temp\\nk_3333.csv"
        direct_summary = {
            **{name: {"min": 1.0, "median": 1.0, "max": 1.0} for name in compiler_compare.MEASUREMENT_NAMES},
            "semantic_sha256": None,
            "semantic_hashes": ["a", "b", "a"],
            "semantic_hash_stable": False,
            "semantic_diff": {
                "target": "display-smoke-run",
                "baseline_trial": 1,
                "divergent_trial": 2,
                "line_number": 1,
                "fields": ["status"],
                "baseline_line": f"RAW {win_temp_1}",
                "divergent_line": f"RAW {spaced_user}",
                "baseline_normalised_line": f"wrote {win_temp_1} ptr=0x00007FF763502801 status=PASS",
                "divergent_normalised_line": f"wrote {spaced_user} ptr=0x00007FF6BA002801 status=FAIL",
            },
        }
        direct_report = self._report_for_summary(direct_summary, [
            {"generated_c_compile_wall_seconds": 1.0, "peak_working_set_bytes": 1,
             "link_wall_seconds": 1.0, "object_bytes": 1, "executable_bytes": 1,
             "semantic_sha256": "a"},
            {"generated_c_compile_wall_seconds": 1.0, "peak_working_set_bytes": 1,
             "link_wall_seconds": 1.0, "object_bytes": 1, "executable_bytes": 1,
             "semantic_sha256": "b"},
            {"generated_c_compile_wall_seconds": 1.0, "peak_working_set_bytes": 1,
             "link_wall_seconds": 1.0, "object_bytes": 1, "executable_bytes": 1,
             "semantic_sha256": "a"},
        ])
        direct_md = compiler_compare.render_markdown(direct_report)
        self.assertNotIn("alice", direct_md)
        self.assertNotIn("Alice", direct_md)
        self.assertNotIn("Smith", direct_md)
        self.assertNotIn("nk_3333", direct_md)
        self.assertNotIn("7FF763502801", direct_md)
        self.assertNotIn("RAW ", direct_md)

    def test_divergent_fields_handle_comma_joined_drive_letters_repeated_keys_and_json_tail(self) -> None:
        self.assertEqual(
            compiler_compare._divergent_fields_on_line("S a=1,b=2,c=3", "S a=1,b=9,c=3"),
            ["b"],
        )
        self.assertEqual(
            compiler_compare._divergent_fields_on_line(
                "DISPLAY_FLIGHT_SMOKE aot=1 host_present=39,38 crc=0x11",
                "DISPLAY_FLIGHT_SMOKE aot=1 host_present=33,34 crc=0x11",
            ),
            ["host_present"],
        )
        self.assertEqual(
            compiler_compare._divergent_fields_on_line(
                "wrote D:\\logs\\x_1111.csv",
                "wrote D:\\logs\\x_2222.csv",
            ),
            [],
        )
        self.assertEqual(
            compiler_compare._divergent_fields_on_line(
                "ch=0 n=1 ch=8 n=3",
                "ch=1 n=1 ch=8 n=3",
            ),
            ["ch"],
        )
        self.assertEqual(
            compiler_compare._divergent_fields_on_line(
                'status=PASS {"frames": 10}',
                'status=PASS {"frames": 11}',
            ),
            ["frames"],
        )

    def test_first_semantic_divergence_handles_inserted_and_reordered_lines(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp)
            # Inserted line before a stable line carrying fields a and b.
            trials_ins = [
                self._make_trial(base / "ins-1", [("display-smoke-run", "hdr\nPERF a=1 b=2\nend\n")]),
                self._make_trial(base / "ins-2", [("display-smoke-run", "hdr\nWARN x=3\nPERF a=1 b=2\nend\n")]),
                self._make_trial(base / "ins-3", [("display-smoke-run", "hdr\nPERF a=1 b=2\nend\n")]),
            ]
            diff_ins = compiler_compare._measurement_summary(trials_ins)["semantic_diff"]
            assert isinstance(diff_ins, dict)
            self.assertEqual(diff_ins["line_number"], 2)
            self.assertEqual(diff_ins["fields"], ["x"])

            # Purely reordered identical lines: no field value changed.
            trials_reord = [
                self._make_trial(base / "reo-1", [("display-smoke-run", "hdr\nPERF a=1 b=2\nWARN x=3\nend\n")]),
                self._make_trial(base / "reo-2", [("display-smoke-run", "hdr\nWARN x=3\nPERF a=1 b=2\nend\n")]),
                self._make_trial(base / "reo-3", [("display-smoke-run", "hdr\nPERF a=1 b=2\nWARN x=3\nend\n")]),
            ]
            diff_reord = compiler_compare._measurement_summary(trials_reord)["semantic_diff"]
            assert isinstance(diff_reord, dict)
            self.assertEqual(diff_reord["fields"], [])

            # Reordered line where only one field changed on the moved line.
            trials_moved = [
                self._make_trial(base / "mov-1", [("display-smoke-run", "hdr\nA a=1\nB b=2 c=5\nend\n")]),
                self._make_trial(base / "mov-2", [("display-smoke-run", "hdr\nB b=9 c=5\nA a=1\nend\n")]),
                self._make_trial(base / "mov-3", [("display-smoke-run", "hdr\nA a=1\nB b=2 c=5\nend\n")]),
            ]
            diff_moved = compiler_compare._measurement_summary(trials_moved)["semantic_diff"]
            assert isinstance(diff_moved, dict)
            self.assertEqual(diff_moved["fields"], ["b"])

    def test_trailing_newline_only_divergence_is_named_case(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp)
            trials = [
                self._make_trial(base / "trial-1", [("cosim-selftest", "PASS\n")]),
                self._make_trial(base / "trial-2", [("cosim-selftest", "PASS")]),
                self._make_trial(base / "trial-3", [("cosim-selftest", "PASS\n")]),
            ]
            summary = compiler_compare._measurement_summary(trials)
            diff = summary["semantic_diff"]
            assert isinstance(diff, dict)
            self.assertEqual(diff["kind"], "trailing_newline")
            self.assertIsNone(diff["line_number"])
            self.assertEqual(diff["fields"], [])
            markdown = compiler_compare.render_markdown(self._report_for_summary(summary, trials))
            self.assertIn("trailing newline", markdown.lower())
            self.assertNotIn("line 1", markdown)
            diff_text = compiler_compare._format_semantic_diff_text(diff)
            self.assertIn("trailing_newline", diff_text)
            self.assertNotIn("line: 1\n", diff_text)

    def test_stale_semantic_diff_txt_is_removed_on_later_stable_run(self) -> None:
        phase = {"unstable": True}

        def scripted_trials(compiler_path: str, make: str, python: str, settings: dict[str, str],
                            build_root: Path, repeats: int, *, env: dict[str, str]) -> list[dict[str, Any]]:
            del compiler_path, make, python, settings, env
            records: list[dict[str, Any]] = []
            for index in range(1, repeats + 1):
                val = 99 if phase["unstable"] and index == 2 else 1
                records.append(self._make_trial(
                    build_root / f"trial-{index}",
                    [("cosim-selftest", f"PASS val={val}\n")],
                ))
            return records

        diff_file = self.output / "gcc" / "default" / "measurements" / "semantic_diff.txt"
        with mock.patch.object(compiler_compare, "_measurement_trials", scripted_trials):
            unstable_report = self.compare()
            self.assertFalse(unstable_report["toolchains"][0]["measurements"]["summary"]["semantic_hash_stable"])
            self.assertTrue(diff_file.is_file())

            phase["unstable"] = False
            stable_report = self.compare()
            self.assertTrue(stable_report["toolchains"][0]["measurements"]["summary"]["semantic_hash_stable"])
            self.assertFalse(diff_file.exists())

            # Also verify a later failing veto cleans up a stale semantic_diff.txt.
            phase["unstable"] = True
            self.compare()
            self.assertTrue(diff_file.is_file())
            self.fake.failing_gate = "display-smoke"
            veto_report = self.compare()
            self.assertEqual(veto_report["toolchains"][0]["status"], compiler_compare.STATUS_FAILED_VETO)
            self.assertFalse(diff_file.exists())

    def test_semantic_hash_preserves_64bit_values_guest_paths_and_previous_normalisation(self) -> None:
        build_root = compiler_compare.ROOT / "build" / "a"
        distinct_pairs = (
            ("acc=0x00000001ff76c43b\n", "acc=0x00000001ff76c43c\n"),
            ("mult hi_lo=0x0000000a00000003\n", "mult hi_lo=0x0000000a00000004\n"),
            ("ticks=0000000004000010\n", "ticks=0000000004000020\n"),
            ("open /PSP_GAME/USRDIR/a.bin ok\n", "open /PSP_GAME/USRDIR/b.bin ok\n"),
            ("file=/PSP_GAME/SYSDIR/EBOOT.BIN n=1\n", "file=/PSP_GAME/SYSDIR/BOOT.BIN n=1\n"),
            ("mount /usr/data1\n", "mount /usr/data2\n"),
        )
        for text_a, text_b in distinct_pairs:
            with self.subTest(pair=(text_a.strip(), text_b.strip())):
                norm_a = compiler_compare._normalise_semantic_output(text_a, build_root)
                norm_b = compiler_compare._normalise_semantic_output(text_b, build_root)
                self.assertEqual(norm_a, text_a)
                self.assertEqual(norm_b, text_b)
                digest_a = compiler_compare._semantic_digest([("cosim-selftest", text_a)], build_root)
                digest_b = compiler_compare._semantic_digest([("cosim-selftest", text_b)], build_root)
                self.assertNotEqual(digest_a, digest_b)

        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp)
            trials = [
                self._make_trial(base / "trial-1", [("cosim-selftest", "acc=0x00000001ff76c43b\n")]),
                self._make_trial(base / "trial-2", [("cosim-selftest", "acc=0x00000001ff76c43c\n")]),
                self._make_trial(base / "trial-3", [("cosim-selftest", "acc=0x00000001ff76c43b\n")]),
            ]
            summary = compiler_compare._measurement_summary(trials)
            self.assertFalse(summary["semantic_hash_stable"])
            diff = summary["semantic_diff"]
            assert isinstance(diff, dict)
            diff_text = compiler_compare._format_semantic_diff_text(diff)
            self.assertIn("acc=0x00000001ff76c43b", diff_text)
            self.assertIn("acc=0x00000001ff76c43c", diff_text)
            with mock.patch.object(compiler_compare, "_measurement_trials", return_value=trials):
                report = self.compare()
            report_summary = report["toolchains"][0]["measurements"]["summary"]
            report_summary["semantic_hash_stable"] = False
            report_summary["semantic_diff"] = diff
            markdown = compiler_compare.render_markdown(report)
            self.assertIn("acc=0x00000001ff76c43b", markdown)
            self.assertIn("acc=0x00000001ff76c43c", markdown)

    def test_align_first_divergence_bounds_pairing_work_on_many_differing_lines(self) -> None:
        count = 300
        lines_a = [
            f"STEP idx={i:04d} a=1 b=2 c=3 d=4 e=5 f=6 g=7 h=8 payload=xxxxxxxx"
            for i in range(count)
        ]
        lines_b = [
            f"STEP idx={i:04d} a=1 b=9 c=3 d=4 e=5 f=6 g=7 h=8 payload=xxxxxxxx"
            for i in range(count)
        ]
        trial_outputs = [
            [{"target": "cosim-selftest", "raw": "\n".join(lines_a) + "\n", "normalized": "\n".join(lines_a) + "\n"}],
            [{"target": "cosim-selftest", "raw": "\n".join(lines_b) + "\n", "normalized": "\n".join(lines_b) + "\n"}],
        ]
        with mock.patch.object(
            compiler_compare, "_extract_line_fields", wraps=compiler_compare._extract_line_fields,
        ) as extract_spy, mock.patch.object(
            compiler_compare.difflib, "SequenceMatcher", wraps=compiler_compare.difflib.SequenceMatcher,
        ) as sm_spy:
            diff = compiler_compare._first_semantic_divergence(trial_outputs, ["h1", "h2"])

        assert isinstance(diff, dict)
        self.assertEqual(diff["kind"], "changed")
        self.assertEqual(diff["line_number"], 1)
        self.assertEqual(diff["fields"], ["b"])
        self.assertLessEqual(extract_spy.call_count, 200)
        self.assertLessEqual(sm_spy.call_count, 1500)

        # Also verify bounded work when an unmatched line is inserted ahead of many differing lines.
        inserted_b = ["WARN x=3", *lines_b]
        inserted_outputs = [
            [{"target": "cosim-selftest", "raw": "\n".join(lines_a) + "\n", "normalized": "\n".join(lines_a) + "\n"}],
            [{"target": "cosim-selftest", "raw": "\n".join(inserted_b) + "\n", "normalized": "\n".join(inserted_b) + "\n"}],
        ]
        with mock.patch.object(
            compiler_compare, "_extract_line_fields", wraps=compiler_compare._extract_line_fields,
        ) as extract_spy2:
            diff_ins = compiler_compare._first_semantic_divergence(inserted_outputs, ["h1", "h2"])
        assert isinstance(diff_ins, dict)
        self.assertLessEqual(extract_spy2.call_count, 200)

    def test_divergent_fields_extract_keys_after_colon_slash_semicolon_and_angle(self) -> None:
        self.assertEqual(
            compiler_compare._divergent_fields_on_line("PERF:frames=3", "PERF:frames=4"),
            ["frames"],
        )
        self.assertEqual(
            compiler_compare._divergent_fields_on_line("PERF:frames=3 x=1", "PERF:frames=4 x=1"),
            ["frames"],
        )
        self.assertEqual(
            compiler_compare._divergent_fields_on_line("<BUILD_ROOT>/x.bin:size=3", "<BUILD_ROOT>/x.bin:size=4"),
            ["size"],
        )
        self.assertEqual(
            compiler_compare._divergent_fields_on_line("S a=1;b=2", "S a=1;b=9"),
            ["b"],
        )
        self.assertEqual(
            compiler_compare._divergent_fields_on_line("/dir/k=1", "/dir/k=2"),
            ["k"],
        )
        self.assertEqual(
            compiler_compare._divergent_fields_on_line("if a==1", "if a==2"),
            [],
        )


class RuntimeWorkloadRunnerTests(unittest.TestCase):
    def _run_with_matrix(self, matrix: dict[str, Any] | None, captured: list[dict[str, Any]], status: int = 0):
        def fake_run(command: list[str], *, env: dict[str, str], **_kwargs):
            output_dir = Path(command[command.index("--output") + 1])
            captured.append({
                "command": command,
                "cc": env.get("CC"),
                "ldflags": env.get("LDFLAGS"),
                "cflags": env.get("CFLAGS"),
            })
            if matrix is not None:
                output_dir.mkdir(parents=True, exist_ok=True)
                (output_dir / "benchmark.json").write_text(json.dumps(matrix), encoding="utf-8")
            return compiler_compare.Outcome(status, "fake runner output\n", 0.1)

        return fake_run

    @staticmethod
    def _matrix() -> dict[str, Any]:
        import run_perf_benchmarks as bench
        return {
            "schema": compiler_compare.PERF_SCHEMA,
            "runs": [{
                "name": name, "targets": list(targets), "status": "PASS",
                "duration_s": 1.25, "summary": "build/perf/audio/perf.json", "output": "PASS",
                "samples": [{"result_sha256": "a" * 64, "cpu_s": 0.01, "wall_s": 0.02,
                             "aot_instruction_count": None, "interpreter_instructions": None}] * 3,
            } for name, targets in bench.WORKLOADS],
        }

    def test_a_matrix_with_a_sample_or_a_workload_missing_fails(self) -> None:
        short, fewer = self._matrix(), self._matrix()
        short["runs"][0]["samples"] = short["runs"][0]["samples"][:2]
        del fewer["runs"][-1]
        for matrix, detail in ((short, "incomplete runtime samples"), (fewer, "incomplete workload matrix")):
            with self.subTest(detail), tempfile.TemporaryDirectory() as temp, \
                    mock.patch.object(compiler_compare, "_run", self._run_with_matrix(matrix, [])):
                result = compiler_compare._workload_measurements(
                    "gcc", "make", sys.executable,
                    {"CFLAGS": "-O2", "LDFLAGS": "-lm", "RECOMP_CC_IS_CLANG_OVERRIDE": "", "LINKER_SELECTION": ""},
                    Path(temp) / "perf", Path(temp) / "build", env={})
                self.assertEqual(result["status"], compiler_compare.GATE_FAIL)
                self.assertIn(detail, result["detail"])

    def test_runtime_matrix_inherits_compiler_flags_and_keeps_workload_times(self) -> None:
        captured: list[dict[str, Any]] = []
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            settings = {
                "CFLAGS": "-O0 -fno-fast-math", "LDFLAGS": "-lm -fuse-ld=lld",
                "RECOMP_CC_IS_CLANG_OVERRIDE": "clang", "LINKER_SELECTION": "lld",
            }
            with mock.patch.object(compiler_compare, "_run",
                                  self._run_with_matrix(self._matrix(), captured)):
                result = compiler_compare._workload_measurements(
                    "C:/msys64/ucrt64/bin/clang.exe", "C:/msys64/ucrt64/bin/mingw32-make.exe",
                    sys.executable, settings, root / "perf", root / "perf-build",
                    env={"PATH": "fake"},
                )
        self.assertEqual(result["status"], compiler_compare.GATE_PASS)
        self.assertEqual(result["workloads"][0]["duration_s"], 1.25)
        self.assertEqual(len(result["workloads"][0]["samples"]), 3)
        self.assertIn("--runtime-repeats", captured[0]["command"])
        self.assertEqual(captured[0]["cc"], "C:/msys64/ucrt64/bin/clang.exe")
        self.assertIn("-fuse-ld=lld", captured[0]["ldflags"])
        self.assertIn("-fno-fast-math", captured[0]["cflags"])
        self.assertIn("--build-prefix", captured[0]["command"])
        make_args = [captured[0]["command"][index + 1]
                     for index, value in enumerate(captured[0]["command"][:-1])
                     if value == "--make-arg"]
        self.assertIn("CC=C:/msys64/ucrt64/bin/clang.exe", make_args)
        self.assertIn("LDFLAGS=-lm -fuse-ld=lld", make_args)
        self.assertIn("PERF_AOT_INSTRUCTIONS=1", make_args)

    def test_missing_runtime_matrix_report_fails_with_its_reason(self) -> None:
        captured: list[dict[str, Any]] = []
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "perf").mkdir()
            (root / "perf" / "benchmark.json").write_text('{"stale": true}', encoding="utf-8")
            with mock.patch.object(compiler_compare, "_run",
                                  self._run_with_matrix(None, captured)):
                result = compiler_compare._workload_measurements(
                    "C:/msys64/ucrt64/bin/gcc.exe", "C:/msys64/ucrt64/bin/mingw32-make.exe",
                    sys.executable, {"CFLAGS": "-O0", "LDFLAGS": "-lm"},
                    root / "perf", root / "perf-build",
                    env={"PATH": "fake"},
                )
        self.assertEqual(result["status"], compiler_compare.GATE_FAIL)
        self.assertIn("benchmark report absent", result["detail"])
        self.assertEqual(result["workloads"], [])

    def test_an_incomplete_benchmark_run_is_no_measurement(self) -> None:
        """A run that ended with an error, one without a workload, and one with too few samples."""
        without = self._matrix()
        del without["runs"][1]
        short = self._matrix()
        short["runs"][0]["samples"] = short["runs"][0]["samples"][:2]
        for matrix, status, reason in (
                (self._matrix(), 1, "incomplete workload matrix or runner exit 1"),
                (without, 0, "incomplete workload matrix or runner exit 0"),
                (short, 0, f"{short['runs'][0]['name']}: incomplete runtime samples")):
            with self.subTest(reason=reason), tempfile.TemporaryDirectory() as temp, \
                    mock.patch.object(compiler_compare, "_run", self._run_with_matrix(matrix, [], status)):
                result = compiler_compare._workload_measurements(
                    "gcc", "make", sys.executable, {"CFLAGS": "-O0", "LDFLAGS": "-lm"},
                    Path(temp) / "perf", Path(temp) / "perf-build", env={"PATH": "fake"})
                self.assertEqual((result["status"], result["detail"]), (compiler_compare.GATE_FAIL, reason))


class WorkloadRuntimeTests(unittest.TestCase):
    def test_both_audio_links_honor_lld(self) -> None:
        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            self.skipTest("TOOLCHAIN_MISSING: needs Make")
        with tempfile.TemporaryDirectory() as scratch:
            for target in ("audio-selftest", "audio-resampler-bench"):
                command = [make, "-n", "-f", "mk/selftests.mk", f"BUILD_ROOT={Path(scratch).as_posix()}", "CC=gcc",
                           "LDFLAGS=-fuse-ld=lld", target]
                recipe = subprocess.check_output(command, cwd=compiler_compare.ROOT, text=True)
                self.assertIn("-fuse-ld=lld", recipe.split(), target)

    def test_host_address_and_pass_times_change_but_guest_results_must_match(self) -> None:
        import run_perf_benchmarks as bench

        def output(name, text):
            child = mock.Mock(return_value=subprocess.CompletedProcess([], 0, text, ""))
            return bench._workload_output(name, bench.ROOT, child)

        for name, first, second in (("cosim", "SR_HOST=0x0x12345678", "SR_HOST=0x0x98765432"),
                                    ("psmf-media", "[h264 @ 0x519000000a80]", "[h264 @ 0x519000000f80]"),
                                    ("audio", "starved_ms=49.1", "starved_ms=51.8"),
                                    ("audio", "starved_ns=42 expected=42", "starved_ns=54 expected=54"),
                                    ("audio-resampler", "passes_ns=12,34", "passes_ns=23,45")):
            expected = output(name, "hash=12 " + first)
            self.assertEqual(expected, output(name, "hash=12 " + second))
            self.assertNotEqual(expected, output(name, "hash=13 " + first))

    def test_bad_repeat_invalidates_the_matrix(self) -> None:
        import run_perf_benchmarks as bench
        from test_perf_summary_diff import summary

        for fault in ("exit", "no summary", "count", "answer"):
            calls = 0

            def child(command, *, env, fault=fault, **kwargs):
                nonlocal calls
                calls += 1
                problem = fault if calls == 2 else ""
                data = summary()
                if problem == "count":
                    data["guest"]["interpreter_instructions"] += 1
                if problem != "no summary":
                    Path(env["SR_PERF_JSON"]).write_text(json.dumps(data))
                done = subprocess.CompletedProcess(command, int(problem == "exit"),
                                                   "wrong" if problem == "answer" else "ok", "")
                return done, 0.01, None

            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as temp, \
                    mock.patch.object(bench, "WORKLOADS", (("audio", ("audio-selftest",)),)), \
                    mock.patch.object(bench, "_run_one", return_value={"name": "audio", "status": "PASS", "output": ""}), \
                    mock.patch.object(bench, "_timed_child", child), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(bench.main(["--make", sys.executable, "--output", temp, "--runtime-repeats", "3"]), 1)
                row = json.loads((Path(temp) / "benchmark.json").read_text())["runs"][0]
                self.assertEqual(row["status"], "FAIL")
                self.assertIn("timing failed", row["output"])

    def test_ladder_still_checks_the_guest_word_and_owns_its_environment(self) -> None:
        import run_perf_benchmarks as bench
        # tests/fixtures/platform_ladder/generate.py defines the ladder's acceptance markers.
        with tempfile.TemporaryDirectory() as temp, mock.patch.dict(os.environ, SR_PERF="1"):
            root = Path(temp)
            empty = subprocess.CompletedProcess([], 0, "", "")
            with mock.patch.object(bench, "_timed_child", return_value=(empty, 0.1, None)) as child:
                with self.assertRaisesRegex(RuntimeError, "runtime evidence omits"):
                    bench._runtime_sample("platform-ladder-fs", root, root)
                self.assertNotIn("SR_PERF", child.call_args.kwargs["env"])

    def test_child_cpu_includes_the_finished_process(self) -> None:
        import run_perf_benchmarks as bench
        # On Windows this reads GetProcessTimes while the child's handle is still open.
        done, wall, cpu = bench._timed_child(
            [sys.executable, "-c", "print(sum(range(10000000)))"], cwd=bench.ROOT, env=os.environ.copy())
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(done.stdout.strip(), "49999995000000")
        self.assertGreater(wall, 0)
        self.assertIsNotNone(cpu)
        assert cpu is not None
        self.assertGreater(cpu, 0)

    def test_one_slow_build_then_only_the_binary(self) -> None:
        import run_perf_benchmarks as bench
        from test_perf_summary_diff import summary

        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            self.skipTest("TOOLCHAIN_MISSING: needs Make")
        if not shutil.which("gcc"):
            self.skipTest("TOOLCHAIN_MISSING: needs GCC")
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            build = root / "audio"
            build.mkdir()
            # The #282 schema in src/rt/perf.c distinguishes a missing census from zero.
            (root / "child.c").write_text(r"""
#include <stdio.h>
#include <stdlib.h>
int main(void) {
    FILE *f = fopen(getenv("SR_PERF_JSON"), "w");
    if (!f) return 1;
    fputs(INPUT, f);
    return fclose(f);
}
""".replace("INPUT", json.dumps(json.dumps(summary()))), encoding="utf-8")
            recipe = root / "Makefile"
            # Make runs these lines in sh, or in cmd where Windows has no sh.
            recipe.write_text(
                'audio-selftest:\n'
                '\t@echo gcc >> "$(BUILD_DIR)/calls"\n'
                '\t@"$(PYTHON)" -c "sum(range(30000000))"\n'
                '\tgcc "$(BUILD_DIR)/../child.c" -o "$(BUILD_DIR)/audio_selftest"\n'
                '\tcd "$(BUILD_DIR)" && "./audio_selftest"\n', encoding="utf-8")
            with mock.patch.object(bench, "WORKLOADS", (("audio", ("audio-selftest",)),)), \
                    contextlib.redirect_stdout(io.StringIO()):
                status = bench.main(["--make", make, "--make-arg=-f" + recipe.as_posix(),
                                     "--output", temp, "--build-prefix", temp, "--runtime-repeats", "3"])
            self.assertEqual(status, 0)
            self.assertEqual((build / "calls").read_text().split(), ["gcc"])
            row = json.loads((root / "benchmark.json").read_text())["runs"][0]
            self.assertEqual(len(row["samples"]), 3)
            for sample in row["samples"]:
                self.assertLess(sample["wall_s"], row["duration_s"] / 2)
                self.assertIsNotNone(sample["cpu_s"])
                self.assertIsNone(sample["aot_instruction_count"])
                self.assertEqual(sample["interpreter_instructions"], 3)


class TimingOnlyWorkloadTests(unittest.TestCase):
    """The platform ladder clears SR_*, so its benchmark runs are timed, not failed."""

    def _run(self, name: str) -> _TimedWorkloadResult:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import run_perf_benchmarks
        done = subprocess.CompletedProcess(args=[], returncode=0, stdout="built and ran\n")
        with tempfile.TemporaryDirectory() as temp, \
                mock.patch.object(run_perf_benchmarks.subprocess, "run", return_value=done):
            return cast(
                _TimedWorkloadResult,
                run_perf_benchmarks._run_one("make", sys.executable, name, (name,), Path(temp),
                                             True, "build/perf-benchmark"),
            )  # _run_one emits these fields; note is optional for timing-only workloads.

    def test_a_ladder_workload_without_a_summary_is_timed_not_failed(self) -> None:
        for name in ("platform-ladder-gap", "platform-ladder-sched", "platform-ladder-fs"):
            record = self._run(name)
            self.assertEqual(record["status"], "PASS", name)
            self.assertIsNone(record["summary"])
            self.assertIn("SR_* namespace rule", record["note"])

    def test_any_other_workload_without_a_summary_still_fails(self) -> None:
        record = self._run("production-smoke-gap")
        self.assertEqual(record["status"], "FAIL")
        self.assertIn("SR_PERF summary was not produced", record["output"])
        self.assertNotIn("note", record)

    def test_every_timing_only_workload_is_a_real_ladder_workload(self) -> None:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import run_perf_benchmarks
        names = {name for name, _targets in run_perf_benchmarks.WORKLOADS}
        self.assertTrue(run_perf_benchmarks.TIMING_ONLY <= names)
        self.assertTrue(all(name.startswith("platform-ladder-") for name in run_perf_benchmarks.TIMING_ONLY))

    def test_runtime_runner_passes_explicit_compiler_and_linker_to_make(self) -> None:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import run_perf_benchmarks
        captured: list[list[str]] = []
        done = subprocess.CompletedProcess(args=[], returncode=0, stdout="built and ran\n")

        def fake_run(command, **_kwargs):
            captured.append(list(command))
            return done

        with tempfile.TemporaryDirectory() as temp, \
                mock.patch.object(run_perf_benchmarks.subprocess, "run", side_effect=fake_run):
            run_perf_benchmarks._run_one(
                "make", sys.executable, "audio", ("audio-selftest",), Path(temp), False,
                "build/cc317/gcc/lld", make_assignments=("CC=C:/msys64/ucrt64/bin/gcc.exe",
                                                        "LDFLAGS=-fuse-ld=lld"),
            )
        self.assertIn("CC=C:/msys64/ucrt64/bin/gcc.exe", captured[0])
        self.assertIn("LDFLAGS=-fuse-ld=lld", captured[0])

    def test_runtime_runner_cli_forwards_make_assignments(self) -> None:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import run_perf_benchmarks
        captured: list[tuple[str, ...]] = []

        def fake_run_one(*_args, make_assignments=(), **_kwargs):
            captured.append(make_assignments)
            return {"name": "audio", "status": "PASS"}

        with tempfile.TemporaryDirectory() as temp, \
                mock.patch.object(run_perf_benchmarks.shutil, "which", return_value="make"), \
                mock.patch.object(run_perf_benchmarks, "WORKLOADS", (("audio", ("audio-selftest",)),)), \
                mock.patch.object(run_perf_benchmarks, "_run_one", side_effect=fake_run_one):
            result = run_perf_benchmarks.main([
                "--make", "make", "--output", temp, "--make-arg", "CC=clang",
                "--make-arg", "LDFLAGS=-fuse-ld=lld",
            ])
        self.assertEqual(result, 0)
        self.assertEqual(captured, [("CC=clang", "LDFLAGS=-fuse-ld=lld")])

    def _main_commands(self, *argv: str) -> tuple[int, list[list[str]]]:
        """main() over one workload with make replaced; returns its status and make commands."""
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import run_perf_benchmarks
        captured: list[list[str]] = []
        done = subprocess.CompletedProcess(args=[], returncode=0, stdout="built and ran\n")

        def fake_run(command, **_kwargs):
            captured.append([str(part) for part in command])
            return done

        with tempfile.TemporaryDirectory() as temp, \
                mock.patch.object(run_perf_benchmarks.shutil, "which", return_value="make"), \
                mock.patch.object(run_perf_benchmarks, "WORKLOADS",
                                  (("platform-ladder-gap", ("platform-ladder-gap",)),)), \
                mock.patch.object(run_perf_benchmarks.subprocess, "run", side_effect=fake_run), \
                contextlib.redirect_stdout(io.StringIO()):
            status = run_perf_benchmarks.main(["--make", "make", "--output", temp, *argv])
        return status, captured

    def test_every_workload_builds_under_its_compilers_own_build_root(self) -> None:
        # Targets such as production-smoke-gap, cosim-selftest and the platform ladder
        # build beneath BUILD_ROOT, so a prefix that set only BUILD_DIR shared their trees.
        _status, commands = self._main_commands("--build-prefix", "build/cc-a")
        make_commands = [command for command in commands if command[0] == "make"]
        self.assertTrue(make_commands)
        for command in make_commands:
            self.assertIn("BUILD_ROOT=build/cc-a", command)

    def test_the_overhead_build_uses_the_same_make_assignments(self) -> None:
        _status, commands = self._main_commands("--build-prefix", "build/cc-a", "--make-arg",
                                                "CC=clang", "--overhead", "--samples", "1")
        overhead = [command for command in commands
                    if "BUILD_DIR=build/cc-a/overhead-build" in command]
        self.assertEqual(len(overhead), 1)
        self.assertIn("CC=clang", overhead[0])

    def test_a_matrix_that_measured_nothing_does_not_pass(self) -> None:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import run_perf_benchmarks
        skipped = {"name": "audio", "status": "SKIP"}
        stderr = io.StringIO()
        with tempfile.TemporaryDirectory() as temp, \
                mock.patch.object(run_perf_benchmarks.shutil, "which", return_value="make"), \
                mock.patch.object(run_perf_benchmarks, "_run_one", return_value=skipped), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
            status = run_perf_benchmarks.main(["--make", "make", "--output", temp])
        self.assertNotEqual(status, 0)
        self.assertIn("SKIP=%d" % len(run_perf_benchmarks.WORKLOADS), stderr.getvalue())

    def test_undecodable_make_output_is_kept_not_fatal(self) -> None:
        # A stray byte is undefined in cp1252 (0x9d) and invalid UTF-8 (0xff).
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import run_perf_benchmarks
        emit = "import sys; sys.stdout.buffer.write(b'before \\x9d\\xff after\\n')"
        with tempfile.TemporaryDirectory() as temp:
            record = run_perf_benchmarks._run_one(
                sys.executable, sys.executable, "audio", ("audio-selftest",), Path(temp), False,
                "build/perf-benchmark", make_assignments=("-c", emit))
        self.assertEqual(record["status"], "PASS", record["output"])
        self.assertIn("before", record["output"])
        self.assertIn("after", record["output"])


if __name__ == "__main__":
    unittest.main()
