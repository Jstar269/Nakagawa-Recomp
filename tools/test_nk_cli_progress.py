# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Unit tests for nk_cli.py build-package --progress-json and --log-file options."""

from __future__ import annotations
from typing import Any

import argparse
import contextlib
import errno
import io
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))

import hle_sources  # noqa: E402
import nk_cli  # noqa: E402
import nk_doctor_checks  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
CLI_PATH = ROOT / "tools" / "nk_cli.py"
# What a make that runs these tests hands on. MAKEFLAGS carries its command line's overrides, and a
# make that a test starts puts them before the environment the test gives it.
_OUTER_MAKE = ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "MAKEOVERRIDES")


def _copy_linux_sdl3(root: Path) -> None:
    _require_whole_sdl3(nk_cli._linux_sdl3_sdk(root.parent / "install", root) / "include", root)


def _copy_android_sdl3(root: Path) -> None:
    _require_whole_sdl3(
        nk_cli._android_sdl3_header_copy(root.parent / "install" / "include", root), root)


def _require_whole_sdl3(include: Path, root: Path) -> None:
    for header in (root.parent / "install" / "include" / "SDL3").iterdir():
        if (include / "SDL3" / header.name).read_bytes() != header.read_bytes():
            raise AssertionError(f"{header.name} is not whole")


class NkCliProgressTests(unittest.TestCase):
    def test_cli_start_defers_the_runtime_dll_stager_until_a_build_needs_it(self) -> None:
        # The runtime DLL stager loads the third-party notice inventory and the codegen
        # planner when it is imported. Only a package build stages DLLs, so importing
        # the CLI in a clean interpreter must not load them. A subprocess keeps an
        # earlier test in this process from loading them first.
        probe = (
            "import json, sys\n"
            "sys.path.insert(0, sys.argv[1])\n"
            "import nk_cli\n"
            "print(json.dumps(sorted(sys.modules)))\n"
        )
        proc = subprocess.run(
            [sys.executable, "-I", "-c", probe, str(ROOT / "tools")],
            cwd=ROOT, capture_output=True, text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        loaded = set(json.loads(proc.stdout.strip().splitlines()[-1]))
        for name in ("stage_runtime_dlls", "package_notices", "title_codegen_plan"):
            self.assertNotIn(name, loaded)

    def test_inspect_takes_user_data_root_like_every_other_subcommand(self) -> None:
        # A new user who gives prepare, launch and build-package a --user-data-root will
        # type it for inspect too. The old spelling --root keeps working.
        with tempfile.TemporaryDirectory() as tmp:
            for flag in ("--user-data-root", "--root"):
                proc = subprocess.run(
                    [sys.executable, "-I", str(CLI_PATH), "inspect", flag,
                     str(Path(tmp) / "data"), str(Path(tmp) / "missing.iso")],
                    cwd=ROOT, capture_output=True, text=True,
                )
                self.assertNotIn("unrecognized arguments", proc.stderr, flag)
                self.assertNotIn("invalid choice", proc.stderr, flag)

    @unittest.skipUnless(os.name == "nt", "the working-directory executable search is Windows behaviour")
    def test_cli_never_resolves_build_tools_from_the_working_directory(self) -> None:
        # The player starts the CLI in the player's own working directory. A file there
        # named like the compiler must not be what the build resolves. The placeholder
        # is an empty file and is never run: only name resolution is checked.
        probe = (
            "import json, os, shutil, sys\n"
            "sys.path.insert(0, sys.argv[1])\n"
            "import nk_cli\n"
            "from nk_core import package_cache\n"
            "print(json.dumps([shutil.which('gcc'),\n"
            "                  package_cache._compiler_executable('gcc', os.environ, None)]))\n"
        )
        environment = {
            key: value for key, value in os.environ.items()
            if key.upper() != "NODEFAULTCURRENTDIRECTORYINEXEPATH"
        }
        with tempfile.TemporaryDirectory(prefix="nk_cli_cwd_tool_") as temp:
            working = Path(temp).resolve()
            (working / "gcc.exe").write_bytes(b"")
            proc = subprocess.run(
                [sys.executable, "-I", "-c", probe, str(ROOT / "tools")],
                cwd=working, env=environment, capture_output=True, text=True,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            for resolved in json.loads(proc.stdout.strip().splitlines()[-1]):
                if resolved is None:
                    continue
                location = (working / resolved).resolve()
                self.assertNotEqual(location.parent, working, resolved)

    def test_sweep_progress_writer_persists_stage_start_and_finish(self) -> None:
        import nk_cli

        with tempfile.TemporaryDirectory(prefix="nk_cli_sweep_progress_") as temp:
            progress_path = Path(temp) / "bringup-progress.json"
            writer = nk_cli._BringupProgressWriter(progress_path)
            writer.start("analyze")
            running = json.loads(progress_path.read_text(encoding="utf-8"))
            self.assertEqual(running["stages"]["analyze"]["status"], "RUNNING")
            started_at = running["stages"]["analyze"]["started_at_unix_ms"]
            self.assertIsNone(running["stages"]["analyze"]["finished_at_unix_ms"])

            writer.finish("analyze", "PASS", 123)
            finished = json.loads(progress_path.read_text(encoding="utf-8"))
            stage = finished["stages"]["analyze"]
            self.assertEqual(stage["status"], "PASS")
            self.assertEqual(stage["started_at_unix_ms"], started_at)
            self.assertGreaterEqual(stage["finished_at_unix_ms"], started_at)
            self.assertEqual(stage["duration_ms"], 123)

    def test_launch_anchors_runtime_lookup_to_cli_checkout(self) -> None:
        import argparse
        from contextlib import redirect_stderr, redirect_stdout
        from io import StringIO
        from unittest.mock import patch

        import nk_cli

        with tempfile.TemporaryDirectory(prefix="nk_cli_launch_paths_") as temp:
            temp_root = Path(temp)
            cli_root = temp_root / "cli checkout"
            other_cwd = temp_root / "invoking checkout"
            game_dir = temp_root / "prepared game"
            runtime_dir = cli_root / "build" / "synthetic"
            runtime_dir.mkdir(parents=True)
            other_cwd.mkdir()
            game_dir.mkdir()
            # The synthetic title declares tests/fixtures/profile_zero as its data
            # root; a game that declares data must find it (#731).
            (cli_root / "tests" / "fixtures" / "profile_zero").mkdir(parents=True)

            executable = runtime_dir / "synthetic.exe"
            executable.write_bytes(b"synthetic runtime fixture")
            (runtime_dir / "synthetic_image.bin").write_bytes(b"synthetic image fixture")
            (game_dir / "manifest.json").write_text(
                json.dumps({"title_id": "synthetic-allegrex-v1"}),
                encoding="utf-8",
            )

            args = argparse.Namespace(
                game_dir=game_dir,
                profile="Standard",
                fps_cap=30,
                software=False,
                user_data_root=None,
            )
            stdout = StringIO()
            stderr = StringIO()
            original_cwd = Path.cwd()
            try:
                os.chdir(other_cwd)
                with (
                    patch.object(nk_cli, "ROOT", cli_root),
                    patch.object(nk_cli.subprocess, "Popen") as popen,
                    patch.dict(os.environ, {"SR_LOOSE_CONTENT_ROOTS": "inherited-root"}),
                    redirect_stdout(stdout),
                    redirect_stderr(stderr),
                ):
                    result = nk_cli.cmd_launch(args)
            finally:
                os.chdir(original_cwd)

        popen.assert_not_called()
        self.assertEqual(result, 0, stderr.getvalue())
        self.assertIn(f"Executable: {executable}", stdout.getvalue())
        self.assertIn("LOOSE_ROOTS: \n", stdout.getvalue())

    def test_launch_cli_defaults_to_psp_scanout_pacing(self) -> None:
        from contextlib import redirect_stdout
        from io import StringIO
        from unittest.mock import patch

        import nk_cli

        stdout = StringIO()
        with patch.object(nk_cli, "RuntimeLauncher") as launcher_class:
            launcher = launcher_class.return_value
            launcher.build_launch_plan.return_value = (
                ["synthetic-runtime.exe"],
                {"SR_FPS_CAP": "native"},
            )
            with patch.object(sys, "argv", ["nk_cli.py", "launch", "synthetic-game"]):
                with redirect_stdout(stdout):
                    self.assertEqual(nk_cli.main(), 0)

        launch_args = launcher.build_launch_plan.call_args
        self.assertIsNotNone(launch_args)
        assert launch_args is not None
        self.assertEqual(launch_args.kwargs["fps_cap"], -1)
        self.assertIn("FPS_CAP:    native", stdout.getvalue())

    def test_bringup_direct_launch_binds_manifest_loose_roots(self) -> None:
        import inspect

        import nk_cli

        source = inspect.getsource(nk_cli._bringup_launch)
        child_env = inspect.getsource(nk_cli._bringup_child_environment)
        self.assertIn("_bringup_child_environment(user_root)", source)
        self.assertIn('env.pop("SR_DATAROOT", None)', child_env)
        self.assertIn('env.pop("SR_LOOSE_CONTENT_ROOTS", None)', child_env)
        self.assertIn('title_manifest.encode_loose_content_roots(manifest, data_root)', source)
        # A manifest without a data root (the generic profile) binds none; a declared
        # data root (a catalogued profile) is still bound.
        self.assertIn("if not declared_data_root:\n            data_root = None", source)
        self.assertIn('if data_root is not None:\n            env["SR_DATAROOT"] = str(data_root)',
                      source)
        self.assertIn('"SR_LOOSE_CONTENT_ROOTS": loose_roots', source)

    def test_compile_progress_message_names_the_part_or_the_link(self) -> None:
        import nk_cli

        self.assertEqual(nk_cli.compile_progress_message(0, 40), "Compiling part 1 of 40")
        self.assertEqual(nk_cli.compile_progress_message(39, 40), "Compiling part 40 of 40")
        self.assertEqual(nk_cli.compile_progress_message(40, 40),
                         "Linking the package (40 of 40 parts compiled)")

    def test_compile_progress_relay_reports_each_new_count(self) -> None:
        import nk_cli

        with tempfile.TemporaryDirectory(prefix="nk_cli_compile_progress_") as temp:
            events_path = Path(temp) / "events.jsonl"
            progress_path = Path(temp) / "compile-progress.jsonl"
            reporter = nk_cli._BuildProgressReporter(events_path)
            relay = nk_cli._CompileProgressRelay(reporter, progress_path, poll_seconds=0.01)
            relay.drain()  # no file yet: nothing to report
            with progress_path.open("w", encoding="utf-8") as stream:
                stream.write('{"completed": 0, "total": 4}\n')
                stream.write('{"completed": 0, "total": 4}\n')  # repeated: reported once
                stream.write('not json\n')
                stream.write('{"completed": 5, "total": 4}\n')  # impossible: ignored
                stream.write('{"completed": 2, "tot')  # still being written
            relay.drain()
            with progress_path.open("a", encoding="utf-8") as stream:
                stream.write('al": 4}\n{"completed": 4, "total": 4}\n')
            with relay:
                pass  # the final drain on exit picks up what is left
            reporter.close()
            rows = [json.loads(line) for line in events_path.read_text(encoding="utf-8").splitlines()]
        self.assertEqual(
            [(row["stage"], row["status"], row["completed"], row["total"]) for row in rows],
            [("compile", "RUNNING", 0, 4), ("compile", "RUNNING", 2, 4), ("compile", "RUNNING", 4, 4)],
        )
        self.assertEqual(rows[1]["message"], "Compiling part 3 of 4")
        self.assertEqual(rows[2]["message"], "Linking the package (4 of 4 parts compiled)")

    def test_compile_progress_relay_survives_removed_progress_folder(self) -> None:
        import nk_cli

        with tempfile.TemporaryDirectory(prefix="nk_cli_compile_progress_") as temp:
            events_path = Path(temp) / "events.jsonl"
            progress_dir = Path(temp) / "nk-compile-progress"
            progress_dir.mkdir()
            progress_path = progress_dir / "compile-progress.jsonl"
            reporter = nk_cli._BuildProgressReporter(events_path)
            relay = nk_cli._CompileProgressRelay(reporter, progress_path, poll_seconds=0.01)
            progress_path.write_text('{"completed": 0, "total": 4}\n', encoding="utf-8")
            relay.drain()
            shutil.rmtree(progress_dir)
            relay.drain()
            with relay:
                pass
            reporter.close()
            rows = [json.loads(line) for line in events_path.read_text(encoding="utf-8").splitlines()]
        self.assertEqual(
            [(row["stage"], row["status"], row["completed"], row["total"]) for row in rows],
            [("compile", "RUNNING", 0, 4)],
        )

    def test_compile_load_notice_scales_with_the_share_of_the_pc(self) -> None:
        import nk_cli

        most = nk_cli.compile_load_notice(8, 8)
        some = nk_cli.compile_load_notice(3, 24)
        self.assertIsNone(nk_cli.compile_load_notice(1, 24))
        self.assertIsNone(nk_cli.compile_load_notice(None, 24))
        self.assertEqual(most, "Building uses most of your device's power for a few minutes, "
                               "so other apps may feel slower until it finishes.")
        self.assertEqual(nk_cli.compile_load_notice(6, 12), most)
        self.assertEqual(nk_cli.compile_load_notice(2, None), most)
        self.assertIn("some of your device's power", some)
        self.assertIn("a little slower", some)
        for text in (most, some):
            for alarm in ("!", "warning", "WARNING", "danger", "overheat", "crash"):
                self.assertNotIn(alarm, text)

    def test_the_builds_words_name_the_device(self) -> None:
        import nk_cli

        for text in (nk_cli.compile_load_notice(8, 8), nk_cli.compile_load_notice(3, 24),
                     nk_cli.compile_load_notice(1, 1, "cpu"), nk_cli.compile_load_notice(1, 8, "memory"),
                     nk_cli.compile_speed_line("balanced", 1, "cpu")):
            self.assertIn("your device", str(text))

    def test_one_job_notice_names_the_planners_reason(self) -> None:
        import nk_cli

        memory = nk_cli.compile_load_notice(1, 24, "memory", 4.2)
        cpu = nk_cli.compile_load_notice(1, 1, "cpu", 3.0)
        override = nk_cli.compile_load_notice(1, 24, "override", 30.0)
        self.assertIn("one part at a time", memory)
        self.assertIn("only 4.2 GB of memory is free", memory)
        self.assertIn("take longer", memory)
        self.assertNotIn("single processor", memory)
        self.assertIn("single processor", cpu)
        self.assertNotIn("memory", cpu)
        self.assertIn("NK_PACKAGE_JOBS", override)
        self.assertNotIn("memory is free", override)
        self.assertIn("low on free memory", nk_cli.compile_load_notice(1, 24, "memory", None))
        # A one-job row from a planner that names no reason keeps saying nothing.
        self.assertIsNone(nk_cli.compile_load_notice(1, 24))
        self.assertIsNone(nk_cli.compile_load_notice(1, 24, "max", 30.0))
        for text in (memory, cpu, override):
            for alarm in ("!", "warning", "WARNING", "danger", "overheat", "crash"):
                self.assertNotIn(alarm, text)

    def test_notes_on_an_android_device_claim_no_duration(self) -> None:
        """A build on the device itself (#4900) claims no time it takes there, which nobody has
        measured. A PC's notes keep theirs, and the default follows sys.platform. Failing
        before: every note said "for a few minutes" on a phone."""
        import nk_cli

        notices = [nk_cli.compile_load_notice(8, 8, device=True), nk_cli.compile_load_notice(3, 24, device=True)]
        self.assertEqual(notices, [
            "Building uses most of your device's power, so other apps may feel slower until it finishes.",
            "Building uses some of your device's power, so other apps may feel a little slower until it finishes."])
        self.assertIn(" for a few minutes, ", str(nk_cli.compile_load_notice(8, 8, device=False)))
        for platform, device in (("android", True), ("win32", False)):
            with patch.object(nk_cli.sys, "platform", platform):
                self.assertEqual(nk_cli.compile_load_notice(8, 8), nk_cli.compile_load_notice(8, 8, device=device))

    def test_compile_progress_relay_passes_the_one_job_reason(self) -> None:
        import nk_cli

        with tempfile.TemporaryDirectory(prefix="nk_cli_compile_notice_") as temp:
            events_path = Path(temp) / "events.jsonl"
            progress_path = Path(temp) / "compile-progress.jsonl"
            reporter = nk_cli._BuildProgressReporter(events_path)
            progress_path.write_text(
                '{"completed": 0, "total": 172, "jobs": 1, "cpus": 24, '
                '"limit": "memory", "free_gb": 4.6}\n',
                encoding="utf-8",
            )
            nk_cli._CompileProgressRelay(reporter, progress_path).drain()
            reporter.close()
            rows = [json.loads(line) for line in events_path.read_text(encoding="utf-8").splitlines()]
        self.assertEqual(rows[0]["notice"], nk_cli.compile_load_notice(1, 24, "memory", 4.6))
        self.assertIn("only 4.6 GB of memory is free", rows[0]["notice"])

    def test_compile_speed_line_names_the_speed_and_what_bound_the_jobs(self) -> None:
        import nk_cli

        line = nk_cli.compile_speed_line
        self.assertEqual(line("background", 2, "background"),
                         "Build speed: Background. 2 parts at a time at low priority.")
        self.assertEqual(line("balanced", 6, "memory", 14.2),
                         "Build speed: Balanced. 6 parts at a time, as many as the free "
                         "memory allows (14.2 GB free).")
        self.assertEqual(line("balanced", 8, "max", 60.0),
                         "Build speed: Balanced. 8 parts at a time, the most Balanced runs; "
                         "Fastest can run more.")
        self.assertEqual(line("fastest", 24, "cpu", 60.0),
                         "Build speed: Fastest. 24 parts at a time, one for each processor.")
        self.assertEqual(line("fastest", 2, "unknown_memory"),
                         "Build speed: Fastest. 2 parts at a time, because the free memory is "
                         "unknown.")
        self.assertEqual(line("background", 1, "memory", 2.4),
                         "Build speed: Background. 1 part at a time at low priority, as many "
                         "as the free memory allows (2.4 GB free).")
        self.assertEqual(line("fastest", 3, "override", 60.0),
                         "Build speed: Fastest, but NK_PACKAGE_JOBS sets 3 parts at a time.")
        # A row from a planner that names no speed keeps the card's bare speed name.
        self.assertIsNone(line(None, 4, "cpu"))
        self.assertIsNone(line("turbo", 4, "cpu"))
        self.assertIsNone(line("balanced", None, "cpu"))
        for speed in ("background", "balanced", "fastest"):
            self.assertTrue(line(speed, 4, "cpu").isascii())

    def test_a_background_build_notes_that_games_come_first(self) -> None:
        import nk_cli

        low = nk_cli.compile_load_notice(2, 24, "background", 30.0, "background")
        self.assertIn("low priority", low)
        self.assertIn("games and other apps come first", low)
        self.assertEqual(nk_cli.compile_load_notice(2, 2, "cpu", 30.0, "background"), low)
        # One job for want of memory still says why: that is what the user can change.
        self.assertIn("only 1.9 GB of memory is free",
                      nk_cli.compile_load_notice(1, 24, "memory", 1.9, "background"))
        self.assertEqual(nk_cli.compile_load_notice(8, 8, "cpu", 30.0, "fastest"),
                         nk_cli.compile_load_notice(8, 8))

    def test_compile_progress_relay_passes_the_speed_line(self) -> None:
        import nk_cli

        with tempfile.TemporaryDirectory(prefix="nk_cli_compile_speed_") as temp:
            events_path = Path(temp) / "events.jsonl"
            progress_path = Path(temp) / "compile-progress.jsonl"
            reporter = nk_cli._BuildProgressReporter(events_path)
            progress_path.write_text(
                '{"completed": 0, "total": 172, "jobs": 2, "cpus": 24, '
                '"limit": "background", "speed": "background", "free_gb": 30.0}\n'
                '{"completed": 1, "total": 172, "jobs": 6, "cpus": 24}\n',
                encoding="utf-8",
            )
            nk_cli._CompileProgressRelay(reporter, progress_path).drain()
            reporter.close()
            rows = [json.loads(line) for line in events_path.read_text(encoding="utf-8").splitlines()]
        self.assertEqual(rows[0]["speed"],
                         "Build speed: Background. 2 parts at a time at low priority.")
        self.assertIn("low priority", rows[0]["notice"])
        self.assertNotIn("speed", rows[1])

    def test_build_speed_names_match_the_planner(self) -> None:
        import nk_cli
        import title_codegen_plan

        self.assertEqual(nk_cli._BUILD_SPEEDS, title_codegen_plan.PACKAGE_BUILD_SPEEDS)
        self.assertEqual(nk_cli._BUILD_SPEED_DEFAULT,
                         title_codegen_plan.PACKAGE_BUILD_SPEED_DEFAULT)
        self.assertEqual(nk_cli._BUILD_SPEED_ENV, title_codegen_plan.PACKAGE_BUILD_SPEED_ENV)
        self.assertEqual(nk_cli._PACKAGE_JOBS_ENV, title_codegen_plan.PACKAGE_BUILD_JOBS_ENV)
        header = (ROOT / "src" / "core" / "nk_platform.h").read_text(encoding="utf-8")
        self.assertIn(f"#define NK_PLATFORM_LOW_PRIORITY_NICE {nk_cli._LOW_PRIORITY_NICE}\n",
                      header.replace("\r\n", "\n"))

    def test_build_log_names_the_speed_and_the_override(self) -> None:
        import nk_cli

        self.assertEqual(nk_cli.build_speed_log_line("background", None),
                         "BUILD_SPEED: background (at most 2 jobs, below normal priority)\n")
        self.assertIn("a job for every logical CPU", nk_cli.build_speed_log_line("fastest", ""))
        overridden = nk_cli.build_speed_log_line("balanced", " 3 ")
        self.assertTrue(overridden.startswith("BUILD_SPEED: balanced ("))
        self.assertIn("NK_PACKAGE_JOBS=3 overrides its job count", overridden)

    def test_build_package_takes_a_build_speed(self) -> None:
        import nk_cli
        from unittest.mock import patch

        parsed: list[object] = []

        def record(args: Any) -> int:
            parsed.append(args.build_speed)
            return 0

        for argv, expected in (
            ([], "balanced"),
            (["--build-speed", "background"], "background"),
            (["--build-speed", "fastest"], "fastest"),
        ):
            with patch.object(sys, "argv", ["nk_cli.py", "build-package", "ULUS10000", *argv]), \
                 patch.object(nk_cli, "_use_utf8_standard_streams"), \
                 patch.object(nk_cli, "cmd_build_package", side_effect=record):
                self.assertEqual(nk_cli.main(), 0)
            self.assertEqual(parsed.pop(), expected)
        refused = subprocess.run(
            [sys.executable, str(CLI_PATH), "build-package", "ULUS10000", "--build-speed", "turbo"],
            capture_output=True, text=True, timeout=120, check=False)
        self.assertEqual(refused.returncode, 2)
        self.assertIn("invalid choice: 'turbo'", refused.stderr)

    def test_a_background_build_lowers_its_own_priority(self) -> None:
        # A Background build started from a terminal runs low as well; the player's child
        # already starts low (nk_platform_spawn_process_at_priority).
        probe = (
            "import os, sys\n"
            "sys.path.insert(0, sys.argv[1])\n"
            "import nk_cli\n"
            "assert nk_cli.lower_build_priority()\n"
            "assert nk_cli.lower_build_priority()  # already low: unchanged\n"
            "if os.name == 'nt':\n"
            "    import ctypes\n"
            "    k = ctypes.WinDLL('kernel32')\n"
            "    k.GetCurrentProcess.restype = ctypes.c_void_p\n"
            "    k.GetPriorityClass.argtypes = [ctypes.c_void_p]\n"
            "    print(hex(k.GetPriorityClass(k.GetCurrentProcess())))\n"
            "else:\n"
            "    print(os.getpriority(os.PRIO_PROCESS, 0))\n"
        )
        done = subprocess.run([sys.executable, "-c", probe, str(ROOT / "tools")],
                              capture_output=True, text=True, timeout=120, check=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        value = done.stdout.strip()
        if os.name == "nt":
            # Below normal, or idle when the test itself was started at idle priority.
            self.assertIn(value, ("0x4000", "0x40"))
        else:
            self.assertGreaterEqual(int(value), 10)

    def test_compile_progress_relay_passes_the_load_notice(self) -> None:
        import nk_cli

        with tempfile.TemporaryDirectory(prefix="nk_cli_compile_notice_") as temp:
            events_path = Path(temp) / "events.jsonl"
            progress_path = Path(temp) / "compile-progress.jsonl"
            reporter = nk_cli._BuildProgressReporter(events_path)
            progress_path.write_text(
                '{"completed": 0, "total": 4, "jobs": 6, "cpus": 24}\n'
                '{"completed": 1, "total": 4, "jobs": 1, "cpus": 24}\n',
                encoding="utf-8",
            )
            nk_cli._CompileProgressRelay(reporter, progress_path).drain()
            reporter.close()
            rows = [json.loads(line) for line in events_path.read_text(encoding="utf-8").splitlines()]
        self.assertEqual(rows[0]["notice"], nk_cli.compile_load_notice(6, 24))
        self.assertNotIn("notice", rows[1])

    def test_build_progress_words_are_plain(self) -> None:
        """#1974: a START or PASS message is the player's build screen headline, so it is in
        plain words with no build-system terms and no "..." (the screen's bar shows that work
        goes on, and the stream is ASCII so no console code page can garble it)."""
        import ast

        tree = ast.parse(CLI_PATH.read_text(encoding="utf-8"))
        jargon = ("AOT", "codegen", "guest", "manifest", "promoted", "Staging", "staging",
                  "content-addressed", "Executable", "executable", "Compilation", "validated")
        messages: list[str] = []
        for node in ast.walk(tree):
            if not (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                    and node.func.attr == "report" and len(node.args) >= 3):
                continue
            status = node.args[1]
            if not (isinstance(status, ast.Constant) and status.value in ("START", "PASS")):
                continue
            message = node.args[2]
            if isinstance(message, ast.Constant) and isinstance(message.value, str):
                messages.append(message.value)
            elif isinstance(message, ast.JoinedStr):
                messages.append("".join(part.value for part in message.values
                                        if isinstance(part, ast.Constant)
                                        and isinstance(part.value, str)))
        self.assertGreaterEqual(len(messages), 10)
        for text in messages:
            with self.subTest(message=text):
                self.assertNotIn("...", text)
                self.assertTrue(text.isascii())
                for term in jargon:
                    self.assertNotIn(term, text)

    def test_progress_events_without_a_count_carry_no_count_fields(self) -> None:
        import nk_cli

        with tempfile.TemporaryDirectory(prefix="nk_cli_progress_fields_") as temp:
            events_path = Path(temp) / "events.jsonl"
            reporter = nk_cli._BuildProgressReporter(events_path)
            reporter.report("compile", "START", "Compiling the translated code")
            reporter.close()
            row = json.loads(events_path.read_text(encoding="utf-8"))
        self.assertEqual(set(row), {"stage", "status", "message"})

    def test_compile_output_reaches_each_destination_once(self) -> None:
        # The player redirects both streams to --log-file. A CLI caller may
        # redirect just one, or keep both separate from the build log.
        cases = ((True, True, 0), (True, True, 7), (True, False, 7), (False, True, 7), (False, False, 7))
        for out_to_log, err_to_log, code in cases:
            with self.subTest(stdout=out_to_log, stderr=err_to_log, code=code), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                log, progress = root / "build.log", root / "progress.jsonl"
                child = root / "planner.py"
                child.write_text(
                    "import os, sys\n"
                    "with open(os.environ['NK_COMPILE_PROGRESS_FILE'], 'w') as f:\n"
                    "    print('{\"completed\": 1, \"total\": 2}', file=f)\n"
                    "print('building')\n"
                    "print('building')\n"
                    "if int(sys.argv[1]):\n"
                    "    print('compiler error: bad input', file=sys.stderr)\n"
                    "sys.exit(int(sys.argv[1]))\n",
                    encoding="utf-8",
                )
                out, err = root / "stdout.txt", io.StringIO()
                reporter = nk_cli._BuildProgressReporter(progress, log)
                with (
                    contextlib.closing(reporter),
                    log.open("a", encoding="utf-8") as redirected,
                    out.open("a", encoding="utf-8") as separate,
                    contextlib.redirect_stdout(redirected if out_to_log else separate),
                    contextlib.redirect_stderr(redirected if err_to_log else err),
                ):
                    st = nk_cli._PackageBuild(
                        args=argparse.Namespace(), stage_observer=None, reporter=reporter,
                        entry={}, entry_root=root, entry_package=root / "package", user_root=root,
                    )
                    nk_cli._package_codegen(st)
                    st.command = [sys.executable, str(child), str(code)]
                    self.assertEqual(nk_cli._package_compile(st), code or None)
                lines = log.read_text(encoding="utf-8").splitlines()
                counts = (sum(line.startswith("COMMAND: ") for line in lines),
                          lines.count("building"), lines.count("compiler error: bad input"))
                self.assertEqual(counts, (1, 2, 1 if code else 0))
                console = out.read_text(encoding="utf-8").splitlines()
                self.assertEqual(console.count("building"), 0 if out_to_log else 2)
                self.assertEqual(sum(line.startswith("COMMAND: ") for line in console), int(not out_to_log))
                self.assertEqual(err.getvalue(), "" if err_to_log else "compiler error: bad input\n")
                events = [json.loads(line) for line in progress.read_text(encoding="utf-8").splitlines()]
                expected = ["START", "RUNNING"] + (["FAIL"] if code else [])
                self.assertEqual([event["status"] for event in events], expected)
                self.assertEqual(events[1]["completed"], 1)
                if code:
                    self.assertIn("compiler error: bad input", events[-1]["message"])

    def test_package_build_passes_the_progress_file_to_the_planner(self) -> None:
        # The planner reads its progress destination from the environment, under the
        # name both modules use.
        import nk_cli
        import title_codegen_plan

        self.assertEqual(nk_cli._COMPILE_PROGRESS_FILE_ENV,
                         title_codegen_plan.COMPILE_PROGRESS_FILE_ENV)
        source = Path(nk_cli.__file__).read_text(encoding="utf-8")
        self.assertIn("compile_environment[_COMPILE_PROGRESS_FILE_ENV] = str(progress_path)", source)
        self.assertIn("with _CompileProgressRelay(reporter, progress_path):", source)

    def test_package_compile_survives_removed_progress_folder_and_cleanup_error(self) -> None:
        # Cleaning up the temporary progress folder at the end of _package_compile must
        # not fail the build when the folder is already gone or hits a cleanup OSError,
        # while a real non-zero planner exit still fails the build.
        cases = (
            ("removed_ok", False, 0),
            ("replaced_cleanup_error_ok", True, 0),
            ("removed_real_failure", False, 7),
        )
        for label, replace_with_file, code in cases:
            with self.subTest(case=label), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                log, progress = root / "build.log", root / "progress.jsonl"
                recorded_dir = root / "recorded_progress_dir.txt"
                child = root / "planner.py"
                child.write_text(
                    "from pathlib import Path\n"
                    "import os, shutil, sys\n"
                    "progress_file = Path(os.environ['NK_COMPILE_PROGRESS_FILE'])\n"
                    "progress_dir = progress_file.parent\n"
                    "Path(sys.argv[1]).write_text(str(progress_dir), encoding='utf-8')\n"
                    "progress_file.write_text('{\"completed\": 1, \"total\": 2}\\n', encoding='utf-8')\n"
                    "shutil.rmtree(progress_dir)\n"
                    "if sys.argv[2] == '1':\n"
                    "    progress_dir.write_text('not a directory', encoding='utf-8')\n"
                    "print('building')\n"
                    "sys.exit(int(sys.argv[3]))\n",
                    encoding="utf-8",
                )
                reporter = nk_cli._BuildProgressReporter(progress, log)
                try:
                    with (
                        contextlib.closing(reporter),
                        log.open("a", encoding="utf-8") as redirected,
                        contextlib.redirect_stdout(redirected),
                        contextlib.redirect_stderr(redirected),
                    ):
                        st = nk_cli._PackageBuild(
                            args=argparse.Namespace(), stage_observer=None, reporter=reporter,
                            entry={}, entry_root=root, entry_package=root / "package", user_root=root,
                        )
                        nk_cli._package_codegen(st)
                        st.command = [
                            sys.executable, str(child),
                            str(recorded_dir), "1" if replace_with_file else "0", str(code),
                        ]
                        result = nk_cli._package_compile(st)
                    self.assertEqual(result, code or None)
                    self.assertIn("building", log.read_text(encoding="utf-8").splitlines())
                finally:
                    if recorded_dir.is_file():
                        temp_path = Path(recorded_dir.read_text(encoding="utf-8").strip())
                        if temp_path.is_file():
                            temp_path.unlink()
                        elif temp_path.is_dir():
                            shutil.rmtree(temp_path)

    def test_progress_warning_never_displaces_build_failure_diagnostic(self) -> None:
        # When the progress folder disappears and Make exits non-zero, the path-free
        # progress warning must never match the CLI, sweep, or compiler-compare failure
        # scanners or trigger PACKAGE_UNSUPPORTED_PATH even if the temp folder name
        # contains those tokens.
        import compiler_compare
        import library_sweep

        planner_driver = (
            "from pathlib import Path\n"
            "import os, sys\n"
            "sys.path.insert(0, sys.argv[1])\n"
            "import title_codegen_plan\n"
            "root = Path(sys.argv[2])\n"
            "make_path = sys.argv[3]\n"
            "progress_file = Path(os.environ['NK_COMPILE_PROGRESS_FILE'])\n"
            "objects = [root / 'part0.o', root / 'part1.o']\n"
            "rc = title_codegen_plan._run_make_with_progress(\n"
            "    [sys.executable, make_path, str(progress_file.parent), *map(str, objects)],\n"
            "    cwd=root,\n"
            "    env=os.environ.copy(),\n"
            "    counter=title_codegen_plan.CompileProgressCounter(objects),\n"
            "    progress_file=progress_file,\n"
            "    jobs=2,\n"
            "    cpus=8,\n"
            "    poll_seconds=0.02,\n"
            ")\n"
            "sys.exit(rc)\n"
        )
        compiler_error = "part0.c:12:5: error: expected ';' before '}' token"
        make_error = "mingw32-make: *** [Makefile:10: part0.o] Error 1"
        cases = (
            ("cannot_find_dir_compiler_and_make_error", "cannot find", True, compiler_error),
            ("cannot_find_dir_make_error_only", "cannot find", False, None),
            (
                "unsupported_path_token_in_temp_dir",
                "PACKAGE_UNSUPPORTED_PATH",
                True,
                compiler_error,
            ),
        )
        real_tempdir: Any = tempfile.TemporaryDirectory
        for label, folder_name, emit_compiler_error, expected_diag in cases:
            with self.subTest(case=label), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                custom_temp = root / folder_name
                custom_temp.mkdir()
                work = root / "work"
                work.mkdir()
                log, progress = root / "build.log", root / "progress.jsonl"
                child = root / "planner.py"
                child.write_text(planner_driver, encoding="utf-8")
                error_lines = ([compiler_error] if emit_compiler_error else []) + [make_error]
                fake_make = root / "fake_make.py"
                fake_make.write_text(
                    "from pathlib import Path\n"
                    "import shutil, sys, time\n"
                    "progress_dir = Path(sys.argv[1])\n"
                    "objects = [Path(p) for p in sys.argv[2:]]\n"
                    "shutil.rmtree(progress_dir)\n"
                    "objects[0].write_bytes(b'obj0')\n"
                    "time.sleep(0.15)\n"
                    f"for line in {error_lines!r}:\n"
                    "    print(line, flush=True)\n"
                    "sys.exit(7)\n",
                    encoding="utf-8",
                )
                reporter = nk_cli._BuildProgressReporter(progress, log)
                with (
                    contextlib.closing(reporter),
                    log.open("a", encoding="utf-8") as redirected,
                    contextlib.redirect_stdout(redirected),
                    contextlib.redirect_stderr(redirected),
                    patch.object(
                        nk_cli.tempfile,
                        "TemporaryDirectory",
                        side_effect=lambda *a, _dir=str(custom_temp), **kw: real_tempdir(
                            *a, dir=_dir, **kw
                        ),
                    ),
                ):
                    st = nk_cli._PackageBuild(
                        args=argparse.Namespace(), stage_observer=None, reporter=reporter,
                        entry={}, entry_root=root, entry_package=root / "package", user_root=root,
                    )
                    nk_cli._package_codegen(st)
                    st.command = [
                        sys.executable, str(child), str(ROOT / "tools"), str(work), str(fake_make),
                    ]
                    result = nk_cli._package_compile(st)

                self.assertEqual(result, 7)
                events = [
                    json.loads(line)
                    for line in progress.read_text(encoding="utf-8").splitlines()
                    if line.strip()
                ]
                fail_events = [
                    ev for ev in events if ev.get("stage") == "compile" and ev.get("status") == "FAIL"
                ]
                self.assertEqual(len(fail_events), 1, events)
                fail_message = fail_events[0]["message"]
                self.assertNotIn("COMPILE_PROGRESS", fail_message)
                self.assertNotIn(folder_name, fail_message)
                if expected_diag is not None:
                    self.assertIn(expected_diag, fail_message)
                else:
                    self.assertTrue(
                        fail_message.startswith("PACKAGE_BUILD_FAILED: build exited with code 7"),
                        fail_message,
                    )

                log_text = log.read_text(encoding="utf-8")
                self.assertIn(
                    "COMPILE_PROGRESS: progress updates stopped (FileNotFoundError).",
                    log_text.splitlines(),
                )
                self.assertEqual(library_sweep._first_build_diagnostic(log), expected_diag)
                self.assertEqual(
                    compiler_compare._first_error(log_text),
                    expected_diag or make_error,
                )

    def test_the_build_failure_names_makes_own_reason(self) -> None:
        # #5959: Make writes the reason of its own stop after "***", which was skipped.
        reason = "APP_IDENTITY_UNSUPPORTED_TARGET: an Android build takes its identity from Gradle"
        first = nk_cli._first_build_diagnostic
        for line, expected in (
            (f"Makefile:365: *** {reason}.  Stop.", reason),
            (f"C:/Program Files/Nakagawa/mk/pipeline.mk:39: *** {reason}.  Stop.", reason),
            ("make: *** No rule to make target 'src/rt/x.c', needed by 'x.o'.  Stop.",
             "No rule to make target 'src/rt/x.c', needed by 'x.o'"),
            ("mingw32-make[1]: *** virtual memory exhausted.  Stop.", "virtual memory exhausted"),
        ):
            with self.subTest(line=line):
                self.assertEqual(first(f"a.c:1:1: warning: unused\n{line}\n"), expected)
                self.assertEqual(
                    nk_cli._package_build_failure_message(line, 2, None),
                    f"PACKAGE_BUILD_FAILED: {expected} (exit code 2)")
                self.assertEqual(first(f"{line}\nb.c:2:3: error: bad\n"), "b.c:2:3: error: bad")
        # Make's notes about a recipe that failed say no reason, and other programs are not Make.
        for line in ("make: *** [Makefile:88: all] Error 2",
                     "make[1]: *** [mk/pipeline.mk:12: x.o] Error 1",
                     "make: *** Waiting for unfinished jobs....",
                     "make: *** Deleting file 'x.o'",
                     "some tool: *** all done"):
            with self.subTest(line=line):
                self.assertIsNone(first(line))
        self.assertEqual(len(first("Makefile:1: *** " + "y" * 1000) or ""), 300)

    def test_package_compile_preserves_split_diagnostic_when_progress_stops(self) -> None:
        # When a child writes a diagnostic in two flushed halves with the progress folder
        # removed between them, deferring the progress notice until after Make exits keeps
        # the diagnostic unbroken so _package_compile reports the compiler's line instead
        # of only the exit code, and on exit 0 the notice is the last line with success.
        import title_codegen_plan

        planner_dir = str(Path(title_codegen_plan.__file__).resolve().parent)
        tools_dir = str(ROOT / "tools")
        planner_driver = (
            "from pathlib import Path\n"
            "import os, sys\n"
            "sys.path.insert(0, sys.argv[2])\n"
            "sys.path.insert(0, sys.argv[1])\n"
            "import title_codegen_plan\n"
            "root = Path(sys.argv[3])\n"
            "make_path = sys.argv[4]\n"
            "failed_marker = Path(sys.argv[5])\n"
            "expected_exit = sys.argv[6]\n"
            "first_half = sys.argv[7]\n"
            "second_half = sys.argv[8]\n"
            "progress_file = Path(os.environ['NK_COMPILE_PROGRESS_FILE'])\n"
            "objects = [root / 'part0.o', root / 'part1.o']\n"
            "real_write = title_codegen_plan._write_compile_progress\n"
            "def observe_write(path, completed, total, load):\n"
            "    exc = real_write(path, completed, total, load)\n"
            "    if exc is not None and not failed_marker.exists():\n"
            "        failed_marker.write_text('failed', encoding='utf-8')\n"
            "    return exc\n"
            "title_codegen_plan._write_compile_progress = observe_write\n"
            "rc = title_codegen_plan._run_make_with_progress(\n"
            "    [\n"
            "        sys.executable, make_path,\n"
            "        str(progress_file.parent), str(progress_file),\n"
            "        str(failed_marker), expected_exit, first_half, second_half,\n"
            "        *map(str, objects),\n"
            "    ],\n"
            "    cwd=root,\n"
            "    env=os.environ.copy(),\n"
            "    counter=title_codegen_plan.CompileProgressCounter(objects),\n"
            "    progress_file=progress_file,\n"
            "    jobs=2,\n"
            "    cpus=8,\n"
            "    poll_seconds=0.02,\n"
            ")\n"
            "sys.exit(rc)\n"
        )
        fake_make_source = (
            "from pathlib import Path\n"
            "import shutil, sys, time\n"
            "progress_dir = Path(sys.argv[1])\n"
            "progress_file = Path(sys.argv[2])\n"
            "failed_marker = Path(sys.argv[3])\n"
            "exit_code = int(sys.argv[4])\n"
            "first_half = sys.argv[5]\n"
            "second_half = sys.argv[6]\n"
            "objects = [Path(p) for p in sys.argv[7:]]\n"
            "assert progress_file.is_file()\n"
            "assert progress_file.read_text(encoding='utf-8').splitlines()\n"
            "sys.stdout.write(first_half)\n"
            "sys.stdout.flush()\n"
            "shutil.rmtree(progress_dir)\n"
            "objects[0].write_bytes(b'obj0')\n"
            "deadline = time.monotonic() + 5.0\n"
            "while not failed_marker.is_file() and time.monotonic() < deadline:\n"
            "    time.sleep(0.02)\n"
            "assert failed_marker.is_file(), 'expected progress write failure while child ran'\n"
            "time.sleep(0.1)\n"
            "sys.stdout.write(second_half + '\\n')\n"
            "sys.stdout.flush()\n"
            "sys.exit(exit_code)\n"
        )
        first_half = "part.c:1: err"
        second_half = "or: real compiler diagnostic"
        expected_line = first_half + second_half
        expected_notice = "COMPILE_PROGRESS: progress updates stopped (FileNotFoundError)."

        for label, expected_exit in (("split_diagnostic_exit_7", 7), ("split_diagnostic_exit_0", 0)):
            with self.subTest(case=label), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                work = root / "work"
                work.mkdir()
                log, progress = root / "build.log", root / "progress.jsonl"
                failed_marker = root / "write_failed.txt"
                child = root / "planner.py"
                child.write_text(planner_driver, encoding="utf-8")
                fake_make = root / "fake_make.py"
                fake_make.write_text(fake_make_source, encoding="utf-8")
                stages: list[tuple[str, str]] = []
                out, err = io.StringIO(), io.StringIO()
                reporter = nk_cli._BuildProgressReporter(progress, log)
                with (
                    contextlib.closing(reporter),
                    contextlib.redirect_stdout(out),
                    contextlib.redirect_stderr(err),
                ):
                    st = nk_cli._PackageBuild(
                        args=argparse.Namespace(),
                        stage_observer=lambda stage, status, _ms, _stages=stages: _stages.append(
                            (stage, status),
                        ),
                        reporter=reporter,
                        entry={},
                        entry_root=root,
                        entry_package=root / "package",
                        user_root=root,
                    )
                    nk_cli._package_codegen(st)
                    st.command = [
                        sys.executable, str(child), planner_dir, tools_dir,
                        str(work), str(fake_make), str(failed_marker),
                        str(expected_exit), first_half, second_half,
                    ]
                    result = nk_cli._package_compile(st)

                self.assertEqual(result, expected_exit or None, err.getvalue())
                out_text = out.getvalue()
                out_lines = out_text.splitlines()
                log_text = log.read_text(encoding="utf-8")
                log_lines = log_text.splitlines()

                self.assertIn(expected_line, out_lines, out_text)
                self.assertIn(expected_line, log_lines, log_text)
                out_notices = [line for line in out_lines if line.startswith("COMPILE_PROGRESS:")]
                log_notices = [line for line in log_lines if line.startswith("COMPILE_PROGRESS:")]
                self.assertEqual(out_notices, [expected_notice], out_text)
                self.assertEqual(log_notices, [expected_notice], log_text)
                self.assertGreater(
                    out_text.index(expected_notice),
                    out_text.index(expected_line) + len(expected_line),
                    out_text,
                )
                self.assertGreater(
                    log_text.index(expected_notice),
                    log_text.index(expected_line) + len(expected_line),
                    log_text,
                )
                self.assertEqual(out_lines[-1], expected_notice, out_text)

                events = [
                    json.loads(line)
                    for line in progress.read_text(encoding="utf-8").splitlines()
                    if line.strip()
                ]
                fail_events = [
                    ev for ev in events if ev.get("stage") == "compile" and ev.get("status") == "FAIL"
                ]
                if expected_exit != 0:
                    self.assertEqual(len(fail_events), 1, events)
                    fail_message = fail_events[0]["message"]
                    self.assertIn(expected_line, fail_message)
                    self.assertNotIn(f"build exited with code {expected_exit}", fail_message)
                    self.assertNotIn("COMPILE_PROGRESS", fail_message)
                    self.assertIn(("compile", "FAIL"), stages)
                else:
                    self.assertEqual(fail_events, [], events)
                    self.assertIn(("compile", "PASS"), stages)
                    self.assertEqual(log_lines[-1], expected_notice, log_text)

    def test_progress_json_invalid_disc_id(self) -> None:
        """Verify --progress-json reports failure for an invalid disc ID format."""
        cmd = [
            sys.executable,
            str(CLI_PATH),
            "build-package",
            "INVALID_DISC",
            "--progress-json",
        ]
        proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
        self.assertNotEqual(proc.returncode, 0)
        lines = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
        self.assertGreaterEqual(len(lines), 1)
        events = [json.loads(line) for line in lines]
        self.assertTrue(all("stage" in ev and "status" in ev and "message" in ev for ev in events))
        self.assertEqual(events[-1]["status"], "FAIL")
        self.assertEqual(events[-1]["stage"], "preflight")

    def test_progress_json_nonexistent_disc_id(self) -> None:
        """Verify --progress-json reports failure when the library entry does not exist."""
        with tempfile.TemporaryDirectory(prefix="nk_cli_prog_test_") as tmpdir:
            user_root = Path(tmpdir)
            cmd = [
                sys.executable,
                str(CLI_PATH),
                "build-package",
                "TEST99999",
                "--user-data-root",
                str(user_root),
                "--progress-json",
            ]
            proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
            self.assertNotEqual(proc.returncode, 0)
            lines = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
            self.assertGreaterEqual(len(lines), 1)
            events = [json.loads(line) for line in lines]
            self.assertEqual(events[0]["status"], "START")
            self.assertEqual(events[0]["stage"], "preflight")
            self.assertEqual(events[-1]["status"], "FAIL")
            self.assertIn("stage", events[-1])

    def _build_from_a_one_record_library(self, iso_path_argument: str | None) -> tuple[int, str]:
        """build-package for a disc ID with one library record whose image is gone: the exit
        status and the message of the last progress event. Nothing here is a real disc image."""
        with tempfile.TemporaryDirectory(prefix="nk_cli_iso_path_test_") as tmpdir:
            user_root = Path(tmpdir)
            recorded = user_root / "old-drive" / "recorded.iso"
            other = user_root / "new-drive" / "other.iso"
            other.parent.mkdir()
            other.write_bytes(b"not a disc image")
            (user_root / "library.json").write_text(json.dumps({
                "schema_version": 1,
                "games": [{
                    "disc_id": "TEST70001",
                    "title_id": "experimental-test70001",
                    "iso_path": str(recorded),
                    "selected_executable": "EBOOT.BIN",
                    "is_experimental": True,
                }],
            }), encoding="utf-8")
            progress = user_root / "progress.jsonl"
            iso_path = {None: None, "recorded": recorded, "other": other}.get(
                iso_path_argument, iso_path_argument)
            args = argparse.Namespace(disc_id="TEST70001", user_data_root=user_root,
                                      iso_path=iso_path, progress_json=str(progress),
                                      log_file=None)
            with contextlib.redirect_stderr(io.StringIO()), contextlib.redirect_stdout(io.StringIO()):
                status = nk_cli.cmd_build_package(args)
            events = [json.loads(line) for line in progress.read_text(encoding="utf-8").splitlines()]
            self.assertEqual([(event["stage"], event["status"]) for event in events],
                             [("preflight", "START"), ("preflight", "FAIL")])
            return status, str(events[-1]["message"])

    def test_iso_path_naming_an_image_the_library_lacks_stops_the_build(self) -> None:
        """#4581: with one record for the disc ID, --iso-path used to be dropped without a
        word and the recorded path opened instead. An image the library does not hold now
        stops the build before any work, with the way to fix it."""
        status, message = self._build_from_a_one_record_library("other")
        self.assertEqual(status, 1)
        self.assertIn("--iso-path names", message)
        self.assertIn("other.iso", message)
        self.assertIn("recorded.iso", message)
        self.assertIn("Nothing was built", message)
        self.assertIn("Add a game", message)
        self.assertNotIn("unavailable", message)

    def test_iso_path_starting_with_a_tilde_without_a_home_folder_is_a_named_stop(self) -> None:
        """#4581 review: a name that starts with ~ when no home folder can be found is a
        stop with a message and a terminal FAIL event, never a traceback."""
        no_home = {name: "" for name in ("HOME", "USERPROFILE", "HOMEDRIVE", "HOMEPATH")}
        with patch.dict(os.environ, no_home):
            for name in ("HOME", "USERPROFILE", "HOMEDRIVE", "HOMEPATH"):
                os.environ.pop(name)
            status, message = self._build_from_a_one_record_library("~other.iso")
        self.assertEqual(status, 1)
        self.assertIn("starts with ~", message)
        self.assertIn("full path", message)

    def test_a_recorded_tilde_path_without_a_home_folder_does_not_hide_the_named_image(self) -> None:
        """#4841: a recorded path that cannot be expanded names no image, so --iso-path still
        finds the other record with the same disc ID."""
        no_home = {name: "" for name in ("HOME", "USERPROFILE", "HOMEDRIVE", "HOMEPATH")}
        with tempfile.TemporaryDirectory(prefix="nk_cli_iso_path_test_") as tmpdir:
            user_root = Path(tmpdir)
            valid = user_root / "valid.iso"
            (user_root / "library.json").write_text(json.dumps({
                "schema_version": 1,
                "games": [{"disc_id": "TEST70001", "title_id": "experimental-test70001",
                           "iso_path": path} for path in ("~unexpandable.iso", str(valid))],
            }), encoding="utf-8")
            with patch.dict(os.environ, no_home):
                for name in no_home:
                    os.environ.pop(name)
                entry = nk_cli._load_library_entry(user_root, "TEST70001", valid)
        self.assertEqual(entry["iso_path"], str(valid))

    def test_a_disc_the_library_lacks_says_to_add_the_named_image(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk_cli_iso_path_test_") as tmpdir:
            user_root = Path(tmpdir)
            (user_root / "library.json").write_text('{"schema_version": 1, "games": []}', encoding="utf-8")
            for iso_path, message in (
                (None, "Library entry TEST70001 was not found."),
                (Path("new.iso"), "Library entry TEST70001 was not found. Add new.iso to the library "
                                  "first (Add a game in the player)."),
            ):
                with self.subTest(iso_path=iso_path):
                    with self.assertRaises(nk_cli.PackageBuildError) as caught:
                        nk_cli._load_library_entry(user_root, "TEST70001", iso_path)
                    self.assertEqual(str(caught.exception), message)

    def test_a_moved_library_image_says_how_to_point_the_library_at_it(self) -> None:
        """#4581: the recorded image is gone (its drive has another letter): the message
        names the recorded path and what to do, with or without --iso-path naming it."""
        for argument in (None, "recorded"):
            with self.subTest(iso_path=argument):
                status, message = self._build_from_a_one_record_library(argument)
                self.assertEqual(status, 1)
                self.assertIn("The library source ISO is unavailable at", message)
                self.assertIn("recorded.iso", message)
                self.assertIn("Add a game", message)
                self.assertNotIn("--iso-path names", message)

    def test_missing_linux_libraries_do_not_hide_what_is_wrong_with_the_game(self) -> None:
        """#4053: a refusal about the game itself comes first. On a Linux PC with no SDL3,
        an encrypted executable is still reported as the encrypted boundary, which the user
        has to clear before any build can run; the library check never answers for it."""
        no_sdl3 = nk_doctor_checks.Sdl3ProviderError("SDL3 dependency is missing.")
        with patch.object(nk_doctor_checks, "discover_sdl3_provider", side_effect=no_sdl3):
            status, events, text, _user_root = self._build_an_encrypted_game()
        self.assertEqual(status, 1)
        self.assertEqual([(event["stage"], event["status"]) for event in events],
                         [("preflight", "START"), ("preflight", "FAIL")])
        self.assertIn("ENCRYPTED_EXECUTABLE", events[-1]["message"])
        self.assertNotIn("BUILD_LIBRARIES_MISSING", text)

    def test_the_installs_own_sdl3_does_not_hide_what_is_wrong_with_the_game(self) -> None:
        """#4053: the install's SDL3 is a step of a build that compiles, so a game the build
        refuses is refused for its own reason whatever state that library is in: damaged
        (which used to answer first, as LINUX_BUNDLED_SDL3_UNUSABLE), or sound (and then
        nothing is copied for a game that will not be built)."""
        from test_iso_parity import linux_install_with_sdl3

        for library in (b"truncated", b"\x7fELF" + b"library bytes"):
            with self.subTest(library=library), \
                    tempfile.TemporaryDirectory(prefix="nk_cli_sdl3_test_") as tmpdir:
                install_bin = linux_install_with_sdl3(Path(tmpdir), library=library)
                with patch.object(nk_cli, "_linux_install_bin", return_value=install_bin), \
                        patch.object(nk_cli, "_linux_sdl3_gap", return_value="missing"), \
                        patch.dict(os.environ, {"SDL3_DIR": "", "SDL3_PATH": ""}):
                    status, events, text, user_root = self._build_an_encrypted_game()
                    self.assertEqual(status, 1)
                    self.assertEqual([(event["stage"], event["status"]) for event in events],
                                     [("preflight", "START"), ("preflight", "FAIL")])
                    self.assertIn("ENCRYPTED_EXECUTABLE", events[-1]["message"])
                    self.assertNotIn("LINUX_BUNDLED_SDL3_UNUSABLE", text)
                    self.assertFalse((user_root / "cache" / "linux-sdl3").exists())

    def _build_an_encrypted_game(self) -> tuple[int, list[dict], str, Path]:
        """build-package on a Linux PC for a game whose executable is still encrypted:
        (exit status, progress events, the progress text, the user data folder)."""
        from test_iso_parity import build_psp_container, create_test_iso_with_executables

        scratch = tempfile.TemporaryDirectory(prefix="nk_cli_libs_test_")
        self.addCleanup(scratch.cleanup)
        user_root = Path(scratch.name)
        iso_path = user_root / "encrypted.iso"
        create_test_iso_with_executables(iso_path, build_psp_container(), disc_id="ULUS99998")
        (user_root / "library.json").write_text(json.dumps({
            "schema_version": 1,
            "games": [{
                "disc_id": "ULUS99998",
                "title_id": "experimental-ulus99998",
                "iso_path": str(iso_path),
                "selected_executable": "EBOOT.BIN",
                "is_experimental": True,
            }],
        }), encoding="utf-8")
        progress = user_root / "progress.jsonl"
        args = argparse.Namespace(disc_id="ULUS99998", user_data_root=user_root,
                                  progress_json=str(progress), log_file=None)
        with patch.object(nk_cli, "_linux_host", return_value=True), \
                contextlib.redirect_stderr(io.StringIO()), \
                contextlib.redirect_stdout(io.StringIO()):
            status = nk_cli.cmd_build_package(args)
        text = progress.read_text(encoding="utf-8")
        return status, [json.loads(line) for line in text.splitlines()], text, user_root

    def _planner_library_check(self, argv_extra: list[str], *, linux: bool = True):
        """Run the package planner on a synthetic title with the library probes replaced.

        Returns (exit status, stderr, whether the probes were asked, whether the planner went
        on past the check). The planner stops at its first step after the check.
        """
        import title_codegen_plan
        from test_iso_parity import build_plain_mips_elf

        refusal = nk_doctor_checks.linux_build_library_gaps(
            {}, sdl3_gap=lambda: "SDL3 dependency is missing.", vulkan_gaps=lambda _environ: (False, True),
            system_read_only=lambda: False).refusal
        assert refusal is not None
        went_on = title_codegen_plan.PackageRouteError("PACKAGE_INVALID_GAME_NAME", "the planner went on")
        with tempfile.TemporaryDirectory(prefix="nk_cli_libs_test_") as tmpdir:
            elf = Path(tmpdir) / "game.elf"
            elf.write_bytes(build_plain_mips_elf())
            output = Path(tmpdir) / "package"
            stderr = io.StringIO()
            with patch.object(title_codegen_plan, "_linux_host", return_value=linux), \
                    patch.object(nk_doctor_checks, "linux_build_library_gaps",
                                 return_value=nk_doctor_checks.BuildLibraryCheck(refusal, None)) as probes, \
                    patch.object(title_codegen_plan, "_package_game_name", side_effect=went_on) as later, \
                    patch.object(title_codegen_plan.subprocess, "run",
                                 side_effect=AssertionError("Make ran")), \
                    contextlib.redirect_stderr(stderr), contextlib.redirect_stdout(io.StringIO()):
                status = title_codegen_plan.main([
                    str(ROOT / "assets" / "titles" / "synthetic-title2.json"), "--package",
                    "--game-elf", str(elf), "--output-dir", str(output), *argv_extra,
                ])
            self.assertFalse(output.exists())
        self.probed_environ = probes.call_args.args[0] if probes.called else {}
        return status, stderr.getvalue(), probes.called, later.called, refusal

    def test_the_planner_refuses_a_linux_build_without_the_development_files_by_name(self) -> None:
        """#4053: asked to, the planner checks before it writes, generates or compiles, and
        prints the refusal the build shows: each missing piece and what provides it."""
        status, stderr, asked, went_on, refusal = self._planner_library_check(
            ["--check-build-libraries"])
        self.assertEqual(status, 2)
        self.assertTrue(asked, "the planner did not check the libraries")
        self.assertFalse(went_on, "the planner went on after the refusal")
        self.assertEqual(stderr, refusal + "\n")
        self.assertTrue(refusal.startswith("BUILD_LIBRARIES_MISSING: "), refusal)
        for words in ("SDL3's development files", "Vulkan's headers (vulkan/vulkan.h)",
                      "libvulkan-dev", "libsdl3-dev", "SDL3-devel on Fedora", "Ubuntu 24.04 has none",
                      "docs/LINUX_DEVELOPMENT.md"):
            self.assertIn(words, refusal)
        self.assertNotIn("loader library", refusal)
        # The player's card keeps 400 characters of the reason after the code.
        self.assertLessEqual(len(refusal) - len("BUILD_LIBRARIES_MISSING: "), 400)
        # The same request for the generated-code stage, the first planner run of a bring-up.
        status, stderr, asked, went_on, _ = self._planner_library_check(
            ["--check-build-libraries", "--aot-stage"])
        self.assertEqual((status, asked, went_on), (2, True, False))
        self.assertEqual(stderr, refusal + "\n")

    def test_the_linux_library_check_names_only_what_is_missing(self) -> None:
        def gaps(sdl3: str | None, vulkan: tuple[bool, bool]) -> str:
            """The refusal, or an empty string when the build may go on."""
            check = nk_doctor_checks.linux_build_library_gaps(
                {}, sdl3_gap=lambda: sdl3, vulkan_gaps=lambda _environ: vulkan,
                system_read_only=lambda: False)
            self.assertIsNone(check.unanswered)
            return str(check.refusal) if check.refusal is not None else ""

        self.assertEqual(gaps(None, (True, True)), "")
        only_loader = gaps(None, (True, False))
        self.assertIn("Vulkan's loader library (libvulkan.so)", only_loader)
        self.assertNotIn("SDL3", only_loader)
        both = gaps(None, (False, False))
        self.assertIn("Vulkan's headers and loader library", both)
        only_sdl3 = gaps("missing", (True, True))
        self.assertIn("SDL3's development files", only_sdl3)
        self.assertNotIn("Vulkan", only_sdl3)
        everything = gaps("missing", (False, False))
        self.assertLessEqual(len(everything) - len("BUILD_LIBRARIES_MISSING: "), 400)

    def test_a_read_only_linux_system_is_sent_to_a_container_for_its_libraries(self) -> None:
        """#4057: SteamOS or Fedora Silverblue cannot add a distribution package in place."""
        def gaps(sdl3: str | None, vulkan: tuple[bool, bool]) -> str | None:
            check = nk_doctor_checks.linux_build_library_gaps(
                {}, sdl3_gap=lambda: sdl3, vulkan_gaps=lambda _environ: vulkan,
                system_read_only=lambda: True)
            self.assertIsNone(check.unanswered)
            return str(check.refusal) if check.refusal is not None else None

        self.assertIsNone(gaps(None, (True, True)))
        refusal = gaps("missing", (False, False))
        assert refusal is not None
        for words in ("SDL3's development files", "Vulkan's headers and loader library",
                      "distrobox", "Build games on a read-only system", "docs/SETUP.md"):
            self.assertIn(words, refusal)
        for words in ("libvulkan-dev", "libsdl3-dev"):
            self.assertNotIn(words, refusal)
        self.assertLessEqual(len(refusal) - len("BUILD_LIBRARIES_MISSING: "), 400)

    @unittest.skipUnless(sys.platform.startswith("linux"), "asks Linux's own file systems")
    def test_a_read_only_system_is_told_from_a_folder_this_user_may_not_write(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            self.assertFalse(nk_doctor_checks.linux_system_read_only(folder))
            self.assertFalse(nk_doctor_checks.linux_system_read_only(folder + "/missing"))
            with patch("os.statvfs") as mount:
                mount.return_value.f_flag = os.ST_RDONLY
                self.assertTrue(nk_doctor_checks.linux_system_read_only(folder))
            # A read-only btrfs subvolume has no mount flag: only the write check's error tells.
            for error, read_only in ((errno.EROFS, True), (errno.EACCES, False)):
                with patch("ctypes.CDLL") as library, patch("ctypes.get_errno", return_value=error):
                    library.return_value.access.return_value = -1
                    self.assertIs(nk_doctor_checks.linux_system_read_only(folder), read_only)

    def test_a_library_check_with_no_answer_is_said_and_the_build_goes_on(self) -> None:
        """#5955: "could not check" is a line of its own. It never says that something is missing,
        and it hides nothing that is."""
        import title_codegen_plan

        def planner(sdl3: str | None, **halves: bool) -> tuple[str, str]:
            """(what the planner printed, the refusal or an empty string)."""
            stdout = io.StringIO()
            refusal = ""
            with patch.object(title_codegen_plan, "_linux_host", return_value=True), \
                    patch.object(nk_doctor_checks, "linux_sdl3_gap", return_value=sdl3), \
                    patch.object(nk_doctor_checks, "linux_vulkan_gaps",
                                 side_effect=nk_doctor_checks.VulkanProbeUnanswered("why not", **halves)), \
                    contextlib.redirect_stdout(stdout):
                try:
                    title_codegen_plan._refuse_missing_build_libraries("host")
                except title_codegen_plan.PackageRouteError as exc:
                    refusal = f"{exc.code}: {exc}"
            return stdout.getvalue(), refusal

        said = ("BUILD_LIBRARIES_UNCHECKED: Vulkan's development files could not be checked: "
                "why not.\n")
        self.assertEqual(planner(None), (said, ""))
        # A gap that is known is still named, with its package.
        for sdl3, halves, named, unnamed in (
                (None, {"header": False}, "Vulkan's headers (vulkan/vulkan.h)", "loader library"),
                (None, {"library": False}, "Vulkan's loader library (libvulkan.so)", "headers"),
                ("missing", {}, "SDL3's development files", "Vulkan")):
            with self.subTest(sdl3=sdl3, halves=halves):
                printed, refusal = planner(sdl3, **halves)
                self.assertEqual(printed, said)
                self.assertTrue(refusal.startswith("BUILD_LIBRARIES_MISSING: "), refusal)
                self.assertIn(named, refusal)
                self.assertNotIn(unnamed, refusal.partition(". For ")[0])
                self.assertIn("libvulkan-dev" if halves else "libsdl3-dev", refusal)
                self.assertNotIn("why not", refusal)

    def test_a_failed_builds_reason_is_never_the_unanswered_library_check(self) -> None:
        """#5955: the build that goes on names its own fault, also one that stops before it
        compiles: the Makefile's reason, or the planner's for a missing Make or compiler."""
        first = nk_cli._first_build_diagnostic
        unchecked = ("BUILD_LIBRARIES_UNCHECKED: Vulkan's development files could not be checked: the "
                     "test link gave no answer, exit 1 (/usr/bin/ld: cannot find -lnk_other).\n")
        self.assertIsNone(first(unchecked))
        self.assertEqual(first(unchecked + "x.c:1:1: error: bad\n"), "x.c:1:1: error: bad")
        stop = ("Makefile:270: *** SDL3 discovery failed: Traceback (most recent call last):   File "
                "\"<string>\", line 1, in <module>     import sys " + "^" * 300 + " PermissionError: "
                "[Errno 13] Permission denied: 'build'.  Stop.\n")
        self.assertEqual(first(stop + unchecked), "SDL3 discovery failed: PermissionError: [Errno 13] "
                                                  "Permission denied: 'build'")
        missing = "PACKAGE_TOOLCHAIN_MISSING: CC='nocc' is not available on PATH"
        self.assertEqual(first(missing + "\n" + unchecked), missing)
        no_room = "Cannot create temporary file in /full/: No space left on device"
        self.assertEqual(first(f"make: *** [mk/a.mk:1: x] Error 1\n{no_room}\n"), no_room)
        # A compiler's own words come first.
        self.assertEqual(first(stop + "x.c:1:1: error: bad\n"), "x.c:1:1: error: bad")

    def test_the_linux_library_check_does_not_run_on_another_host_or_for_android(self) -> None:
        import title_codegen_plan

        # Not asked: the planner goes on without the probes.
        status, stderr, asked, went_on, _ = self._planner_library_check([])
        self.assertEqual((status, asked, went_on), (2, False, True), stderr)
        self.assertNotIn("BUILD_LIBRARIES_MISSING", stderr)
        # Asked on another host, or for an Android export, which bring their own SDL3 and Vulkan.
        status, stderr, asked, went_on, _ = self._planner_library_check(
            ["--check-build-libraries"], linux=False)
        self.assertEqual((status, asked, went_on), (2, False, True), stderr)
        refuse = AssertionError("the Linux library check ran")
        with patch.object(title_codegen_plan, "_linux_host", return_value=True), \
                patch.object(nk_doctor_checks, "linux_build_library_gaps", side_effect=refuse):
            title_codegen_plan._refuse_missing_build_libraries("android")
        # The request belongs to a package build.
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            title_codegen_plan.main([str(ROOT / "assets" / "titles" / "synthetic-title2.json"),
                                     "--check-build-libraries"])

    def _linux_install(self, tmp: Path) -> Path:
        """An unpacked release: bin/ with the SDL3 library and headers, and source/ beside it."""
        from test_iso_parity import linux_install_with_sdl3

        install_bin: Path = linux_install_with_sdl3(tmp)
        return install_bin

    def test_a_linux_install_without_a_system_sdl3_builds_against_its_own(self) -> None:
        """#4053: Ubuntu 24.04 packages no SDL3. The install's library and headers become an
        SDL3_DIR, and the game looks for the library beside itself."""
        with tempfile.TemporaryDirectory(prefix="nk_cli_sdl3_test_") as tmpdir:
            tmp = Path(tmpdir)
            install_bin = self._linux_install(tmp)
            user_root = tmp / "data"
            user_root.mkdir()
            with patch.object(nk_cli, "_linux_install_bin", return_value=install_bin):
                overrides = nk_cli._linux_bundled_sdl3_environment(
                    user_root, {}, sdl3_gap=lambda: "SDL3 dependency is missing.")
                again = nk_cli._linux_bundled_sdl3_environment(
                    user_root, {}, sdl3_gap=lambda: "SDL3 dependency is missing.")
            self.assertEqual(overrides, again)
            self.assertEqual(sorted(overrides),
                             ["NK_LINUX_BUNDLED_SDL3", "RUNTIME_RUNPATH_ORIGIN", "SDL3_DIR"])
            self.assertEqual(overrides["RUNTIME_RUNPATH_ORIGIN"], ".")
            self.assertEqual(Path(overrides["NK_LINUX_BUNDLED_SDL3"]), install_bin / "libSDL3.so.0")
            sdk = Path(overrides["SDL3_DIR"])
            self.assertEqual(sdk.parent, user_root / "cache" / "linux-sdl3")
            self.assertEqual((sdk / "lib" / "libSDL3.so").read_bytes(),
                             (install_bin / "libSDL3.so.0").read_bytes())
            self.assertEqual(sorted(path.name for path in (sdk / "include" / "SDL3").iterdir()),
                             ["SDL.h", "SDL_vulkan.h"])
            # The project's own discovery accepts the folder as an explicit SDL3.
            provider = nk_doctor_checks.discover_sdl3_provider(explicit=sdk)
            self.assertEqual(provider.import_lib, (sdk / "lib" / "libSDL3.so").resolve())
            # A stopped copy (no completion mark) is made again.
            (sdk / ".complete").unlink()
            (sdk / "lib" / "libSDL3.so").write_bytes(b"half")
            with patch.object(nk_cli, "_linux_install_bin", return_value=install_bin):
                nk_cli._linux_bundled_sdl3_environment(user_root, {}, sdl3_gap=lambda: "missing")
            self.assertEqual((sdk / "lib" / "libSDL3.so").read_bytes(),
                             (install_bin / "libSDL3.so.0").read_bytes())

    def test_four_first_builds_at_once_each_get_the_whole_sdl3(self) -> None:
        """#5958: the shared SDL3 folder is whole for each build that uses it, on an empty
        cache and where a folder marked complete lacks files."""
        from test_package_cache import in_four_processes

        with tempfile.TemporaryDirectory(prefix="nk_cli_sdl3_test_") as tmpdir:
            tmp = Path(tmpdir).resolve()
            headers = tmp / "install" / "include" / "SDL3"
            headers.mkdir(parents=True)
            for index in range(60):
                # Declarations, as in a real header: 500 equal comment lines cost Microsoft
                # Defender about 10 s in each open of some of these files.
                (headers / f"SDL_{index}.h").write_text("".join(
                    f"extern int SDL_Synthetic{index}_{line}(void);\n" for line in range(100)),
                    encoding="ascii")
            (tmp / "install" / "libSDL3.so.0").write_bytes(b"\x7fELF" + bytes(1 << 20))
            for name, copy in (("linux", _copy_linux_sdl3), ("android", _copy_android_sdl3)):
                roots = [tmp / f"{name}-{index}" for index in range(20)]
                for root in roots:
                    root.mkdir()
                for root in roots[10:]:
                    copy(root)
                    for damaged in (root / "cache").rglob("SDL_1*.h"):
                        damaged.unlink()
                with self.subTest(name):
                    self.assertEqual(in_four_processes(copy, roots), [])
                    for index, root in enumerate(roots):
                        folders = list((root / "cache" / f"{name}-sdl3").iterdir())
                        shared = [path for path in folders if not path.name.startswith(".")]
                        self.assertEqual(len(shared), 1)
                        self.assertTrue(nk_cli.package_cache._folder_is_whole(shared[0], ""))
                        # Windows refuses to replace a file that another build reads. A build
                        # that it refuses for too long uses, and keeps, a folder of its own.
                        if index < 10 or os.name != "nt":
                            self.assertEqual(folders, shared)

    def test_the_installs_sdl3_is_not_used_when_another_is_named_present_or_none_is_carried(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk_cli_sdl3_test_") as tmpdir:
            tmp = Path(tmpdir)
            install_bin = self._linux_install(tmp)
            user_root = tmp / "data"
            user_root.mkdir()

            def overrides(environ: dict[str, str], gap: str | None) -> dict[str, str]:
                with patch.object(nk_cli, "_linux_install_bin", return_value=install_bin):
                    return dict(nk_cli._linux_bundled_sdl3_environment(
                        user_root, environ, sdl3_gap=lambda: gap))

            self.assertEqual(overrides({"SDL3_DIR": "/opt/sdl3"}, "missing"), {})
            self.assertEqual(overrides({"SDL3_PATH": "/opt/sdl3"}, "missing"), {})
            self.assertEqual(overrides({}, None), {})  # the system has SDL3: as before
            (install_bin / "include" / "SDL3" / "SDL.h").unlink()
            self.assertEqual(overrides({}, "missing"), {})  # a development checkout
            self.assertFalse((user_root / "cache").exists())
            (install_bin / "include" / "SDL3" / "SDL.h").write_text("/* SDL.h */\n", encoding="ascii")
            (install_bin / "libSDL3.so.0").write_bytes(b"not a library")
            with self.assertRaisesRegex(nk_cli.PackageBuildError, "LINUX_BUNDLED_SDL3_UNUSABLE"):
                overrides({}, "missing")

    def test_a_game_linked_with_the_installs_sdl3_gets_its_own_copy(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk_cli_sdl3_test_") as tmpdir:
            tmp = Path(tmpdir)
            install_bin = self._linux_install(tmp)
            package = tmp / "package"
            package.mkdir()
            nk_cli._stage_linux_bundled_sdl3(package, {})
            self.assertEqual(list(package.iterdir()), [])
            environ = {"NK_LINUX_BUNDLED_SDL3": str(install_bin / "libSDL3.so.0")}
            nk_cli._stage_linux_bundled_sdl3(package, environ)
            self.assertEqual((package / "libSDL3.so.0").read_bytes(),
                             (install_bin / "libSDL3.so.0").read_bytes())
            (install_bin / "libSDL3.so.0").unlink()
            with self.assertRaisesRegex(nk_cli.PackageBuildError, "LINUX_BUNDLED_SDL3_UNUSABLE"):
                nk_cli._stage_linux_bundled_sdl3(package, environ)
            # The package step calls it for a Linux build for this PC only.
            calls: list[Path] = []
            with patch.object(nk_cli, "_stage_linux_bundled_sdl3",
                              side_effect=lambda folder, _environ: calls.append(folder)), \
                    patch.object(nk_cli, "_windows_host", return_value=False):
                with patch.object(nk_cli, "_linux_host", return_value=True):
                    nk_cli._stage_runtime_assets(package, target="host")
                    nk_cli._stage_runtime_assets(package, target="android")
                with patch.object(nk_cli, "_linux_host", return_value=False):
                    nk_cli._stage_runtime_assets(package, target="host")
            self.assertEqual(calls, [package])

    def test_the_vulkan_probe_asks_make_with_the_builds_own_flags(self) -> None:
        """#4053, #4097: the probe names no folder and reads no argument of LIBS. Make
        evaluates the Makefile in the build's environment, runs the header through the compile
        flags and links a program calling the loader's entry point with the title's link flags
        and its whole LIBS; the answer is who the linker says defines that symbol."""
        rule = nk_doctor_checks._VULKAN_PROBE_RULE
        evals = nk_doctor_checks._VULKAN_PROBE_EVALS
        for variable in ("$(CC) -E -x c $(CFLAGS) -", "$(CC) $(CFLAGS) $(LDFLAGS) ",
                         "-x c - -x none $(LIBS) -Wl,--trace-symbol=vkGetInstanceProcAddr ",
                         "return vkGetInstanceProcAddr((void *)0, \"\") != (void *)0;"):
            self.assertIn(variable, rule)
        self.assertEqual(evals, (".PHONY: nk-vulkan-build-probe", rule))
        # The header and the loader are separate recipe lines, so each answer has its shell;
        # the loader's needs no Vulkan header.
        lines = rule.splitlines()
        self.assertEqual([line[:2] for line in lines[1:]], ["\t-", "\t-"])
        self.assertNotIn("#include", lines[2])
        self.assertIn('2>"$(BUILD_ROOT)/nk-vulkan-header.txt"', lines[1])
        for folder in ("/lib", "/Lib", "/include", "/usr", "VULKAN_SDK", "-L", "-I", "case "):
            for text in evals:
                self.assertNotIn(folder, text)
        calls: list[tuple[list[str], dict]] = []

        def make(output: str, link: str | None = None, compiler: str | None = None):
            def run(command, **kwargs):
                calls.append((command, kwargs))
                build_root = ROOT / command[2].partition("=")[2]
                self.assertTrue(build_root.is_dir(), command)
                if compiler is not None:
                    (build_root / "nk-vulkan-header.txt").write_text(compiler, encoding="utf-8")
                if link is not None:
                    (build_root / "nk-vulkan-link.txt").write_text(link, encoding="utf-8")
                return subprocess.CompletedProcess(command, 0, output, "make: said this\n")
            return run

        def probe(output: str, environ: dict[str, str], link: str | None = None,
                  compiler: str | None = None, **kwargs) -> tuple[bool, bool]:
            with patch.object(nk_doctor_checks.shutil, "which",
                              side_effect=lambda name, path=None: f"{path}/{name}"), \
                    patch.object(nk_doctor_checks.subprocess, "run",
                                 side_effect=make(output, link, compiler)):
                found: tuple[bool, bool] = nk_doctor_checks.linux_vulkan_gaps(environ, **kwargs)
            return found

        def unanswered(output: str, link: str | None, reason: str, compiler: str | None = None,
                       halves: tuple[bool, bool] = (True, True)) -> None:
            """No answer for `reason`; `halves` is False where a half is known to be missing."""
            with self.assertRaisesRegex(nk_doctor_checks.VulkanProbeUnanswered, reason) as caught:
                probe(output, environ, link, compiler)
            self.assertEqual((caught.exception.header, caught.exception.library), halves)

        environ = {"PATH": "/tools", "VULKAN_SDK": "/sdk", "CC": "clang"}
        linked = "NK_VULKAN_LINK_STATUS=0\n"
        failed = "NK_VULKAN_LINK_STATUS=1\n"
        # What GNU ld, gold and lld print for --trace-symbol (the GNU and gold forms as
        # measured with binutils 2.42 for #4097).
        referenced = "/usr/bin/ld: cc1.o: reference to vkGetInstanceProcAddr\n"
        definitions = ("/usr/bin/ld: vk dir/libvulkan.so: definition of vkGetInstanceProcAddr",
                       "vk/libvulkan_nk_static.a(m.o): definition of vkGetInstanceProcAddr",
                       "shim/libnk_shim.so: definition of vkGetInstanceProcAddr",
                       "libvulkan.so.1: shared definition of vkGetInstanceProcAddr",
                       "libvulkan.a: lazy definition of vkGetInstanceProcAddr")
        defined = referenced + definitions[0] + "\n"
        no_header = "<stdin>:1:10: fatal error: vulkan/vulkan.h: No such file or directory\n"
        self.assertEqual(probe("NK_VULKAN_HEADER=failed\n" + linked, environ, defined, no_header),
                         (False, True))
        command, kwargs = calls[0]
        self.assertEqual(command[:2], ["/tools/make", "--no-print-directory"])
        # Below the build folder, by a name with no space in it wherever this source tree is.
        self.assertRegex(command[2], r"^BUILD_ROOT=build/nk-vulkan-probe-\w+$")
        self.assertFalse((ROOT / command[2].partition("=")[2]).exists(), "the probe's folder was left")
        self.assertEqual(command[3:-1:2], ["--eval"] * len(evals))
        self.assertEqual(tuple(command[4:-1:2]), evals)
        self.assertEqual(command[-1], "nk-vulkan-build-probe")
        # The build's environment as it is (VULKAN_SDK, CC, LDFLAGS are Make's to read), in
        # the folder whose Makefile the build runs. Only the language is set: the answer is read
        # from the linker's English words.
        self.assertEqual(kwargs["env"], {**environ, "LC_ALL": "C", "LANGUAGE": ""})
        self.assertNotIn("LC_ALL", environ)
        self.assertEqual(Path(kwargs["cwd"]), ROOT)
        self.assertEqual(probe("NK_VULKAN_HEADER=found\n" + linked, environ, defined,
                               make_command="gmake"), (True, True))
        self.assertEqual(calls[-1][0][0], "/tools/gmake")
        header = "codegen profile: 0\nNK_VULKAN_HEADER=found\n"
        # Found: a file the link reads defines the entry point, in each way a linker says so,
        # whether the link succeeded or failed for another library.
        for definition in definitions:
            for status, other in ((linked, ""), (failed, "ld: cannot find -lSDL3\n")):
                with self.subTest(definition=definition, status=status):
                    self.assertEqual(probe(header + status, environ,
                                           f"{referenced}{other}{definition}\n"), (True, True))
        # Missing: the linker could not find a Vulkan library it was asked for (that wins
        # over a definition elsewhere), or it referenced the entry point and found no
        # definition: an unresolved reference, or a link whose flags let it succeed anyway.
        for said in ("/usr/bin/ld: cannot find -lvulkan: No such file or directory",
                     "/usr/bin/ld.gold: error: cannot find -l:libvulkan nk.so.1",
                     "/usr/bin/ld: cannot find /opt/x y/libvulkan.so: No such file or directory",
                     "ld.lld: error: cannot open /opt/libvulkan.so: No such file or directory",
                     "ld.lld: error: unable to find library -lvulkan-1"):
            with self.subTest(said=said):
                self.assertEqual(probe(header + failed, environ, f"{defined}{said}\n"),
                                 (True, False))
        for status, said in ((failed, "<stdin>:(.text+0x18): undefined reference to "
                                      "`vkGetInstanceProcAddr'"),
                             (failed, "cc1.o:<stdin>:function main:(.text+0x18): error: "
                                      "undefined reference to 'vkGetInstanceProcAddr'"),
                             (failed, "ld.lld: error: undefined symbol: vkGetInstanceProcAddr"),
                             (linked, "<stdin>:(.text+0x18): warning: undefined reference to "
                                      "`vkGetInstanceProcAddr'"),
                             (linked, "")):
            with self.subTest(said=said, status=status):
                self.assertEqual(probe(header + status, environ, f"{referenced}{said}\n"),
                                 (True, False))
        # No answer is never "found": a link that succeeded or failed without the linker
        # reporting the reference (no trace, or it stopped before resolving symbols), a
        # failure with a reference but no word on the symbol, a mention that is not the
        # linker's line, or no status, no header answer, or an answer that is not a line.
        unanswered(header + linked, "", "^the test link gave no answer, exit 0$")
        unanswered(header + failed, "/usr/bin/ld: unrecognized option '--nope'\n"
                   "collect2: error: ld returned 1 exit status\n",
                   "^the test link gave no answer, exit 1 ./usr/bin/ld: unrecognized option '--nope'.$")
        # A Vulkan library that is there and cannot be read is not a missing one.
        for reason in ("Permission denied", "file format not recognized"):
            unanswered(header + failed, f"{referenced}/usr/bin/ld: cannot find /x/libvulkan.so: {reason}\n",
                       reason)
        unanswered(header + failed, referenced + "/usr/bin/ld: cannot find -lnk_other\n",
                   "cannot find -lnk_other")
        unanswered(header + failed, "x: reference to vkGetInstanceProcAddr2\n"
                   "y: definition of vkGetInstanceProcAddr (copy)\n", "gave no answer")
        unanswered(header, None, "did not run the link check .make: said this.")
        unanswered("echo NK_VULKAN_LINK_STATUS=0; fi\n" + linked, defined,
                   "did not run the header check")
        unanswered(header + "NK_VULKAN_LINK_STATUS=\n", defined, "did not run the link check")
        unanswered(header + linked + failed, defined, "did not run the link check")
        unanswered("", None, "did not run the header check")
        # The header is missing only by the compiler's own word, in GCC's and Clang's form.
        failed_header = "NK_VULKAN_HEADER=failed\n" + linked
        for said in (no_header, "<stdin>:1:10: fatal error: 'vulkan/vulkan.h' file not found\n",
                     "<stdin>:1:27: error: no include path in which to search for vulkan/vulkan.h\n",
                     "/i/vulkan/vulkan.h:11:10: fatal error: vk_platform.h: No such file or directory\n"):
            with self.subTest(said=said):
                self.assertEqual(probe(failed_header, environ, defined, said), (False, True))
        for said in ("clang: error: unknown argument: '--nope'",
                     "<stdin>:1:10: fatal error: vulkan/vulkan.h: Permission denied",
                     "/i/vulkan/vulkan.h:64:10: fatal error: X11/Xlib.h: No such file or directory"):
            with self.subTest(said=said):
                unanswered(failed_header, defined, f"the compiler could not check the header .{said}.$",
                           f"{said}\n   64 | #include <X11/Xlib.h>\ncompilation terminated.\n")
        unanswered(failed_header, defined, "the compiler could not check the header$")
        # One half with no answer does not hide that the other is missing.
        unanswered("NK_VULKAN_HEADER=failed\n" + failed, "", "test link", no_header, (False, True))
        unanswered(failed_header, "ld: cannot find -lvulkan\n", "check the header", "", (True, False))
        ran = len(calls)
        for missing in ("make", "clang"):
            with patch.object(nk_doctor_checks.shutil, "which",
                              side_effect=lambda name, path=None, missing=missing:
                              None if name == missing else f"/tools/{name}"), \
                    patch.object(nk_doctor_checks.subprocess, "run", side_effect=make("")), \
                    self.assertRaisesRegex(nk_doctor_checks.VulkanProbeUnanswered,
                                           f"^{missing} was not found$"):
                nk_doctor_checks.linux_vulkan_gaps(environ)
        self.assertEqual(len(calls), ran)
        for error, reason in ((OSError("no make"), "the check could not run .no make."),
                              (subprocess.TimeoutExpired("make", 120),
                               "Make took longer than 120 seconds")):
            with patch.object(nk_doctor_checks.shutil, "which", return_value="/tools/x"), \
                    patch.object(nk_doctor_checks.subprocess, "run", side_effect=error), \
                    self.assertRaisesRegex(nk_doctor_checks.VulkanProbeUnanswered,
                                           reason):
                nk_doctor_checks.linux_vulkan_gaps(environ)

    def test_the_library_check_asks_the_make_the_build_will_run(self) -> None:
        import title_codegen_plan

        asked: list[tuple[dict, dict]] = []

        def vulkan(environ, **kwargs):
            asked.append((dict(environ), kwargs))
            return True, False

        with patch.object(nk_doctor_checks, "linux_vulkan_gaps", side_effect=vulkan):
            refusal = nk_doctor_checks.linux_build_library_gaps(
                {"PATH": "/tools"}, sdl3_gap=lambda: None, make_command="gmake").refusal
        self.assertEqual(asked, [({"PATH": "/tools"}, {"make_command": "gmake"})])
        self.assertIn("Vulkan's loader library (libvulkan.so)", str(refusal))
        # The planner asks in its own environment. That environment is replaced by a small
        # synthetic one, so a failing comparison can only print these names and never the
        # runner's own variables.
        planner_environ = {"PATH": "/nk-4053-tools", "NK_4053_PLANNER_ENVIRONMENT": "1"}
        with patch.object(title_codegen_plan, "_linux_host", return_value=True), \
                patch.object(title_codegen_plan.os, "environ", planner_environ), \
                patch.object(nk_doctor_checks, "linux_build_library_gaps",
                             return_value=nk_doctor_checks.BuildLibraryCheck(None, None)) as gaps:
            title_codegen_plan._refuse_missing_build_libraries("host", "gmake", "/nk/python3.14")
        # With the Python the build hands Make: a Linux system may have no `python` command.
        gaps.assert_called_once_with({**planner_environ, "PYTHON": "/nk/python3.14"},
                                     make_command="gmake")

    def test_the_planner_checks_the_libraries_with_its_own_python(self) -> None:
        self._planner_library_check(["--check-build-libraries", "--python-command", "/nk/python3.14"])
        self.assertEqual(self.probed_environ["PYTHON"], "/nk/python3.14")

    @unittest.skipUnless(sys.platform.startswith("linux"),
                         "LINUX_ONLY: the Vulkan probe runs the Linux build's own Make and compiler")
    @patch.dict(os.environ, {"MAKEFLAGS": " -- PYTHON=python", "MAKELEVEL": "1"})
    def test_the_real_library_check_needs_no_python_command(self) -> None:
        """Ubuntu 24.04 has no `python` command. Make runs its tools with $(PYTHON), so without
        the planner's Python every new game build was refused."""
        import shutil
        import title_codegen_plan

        with self._loader_stand_in() as environ:
            commands = Path(environ["VULKAN_SDK"]) / "commands"
            commands.mkdir()
            for folder in environ["PATH"].split(os.pathsep):
                for tool in Path(folder).glob("*"):
                    if tool.name not in ("python", "python3") and not (commands / tool.name).is_symlink():
                        (commands / tool.name).symlink_to(tool)
            environ["PATH"] = str(commands)
            self.assertIsNone(shutil.which("python", path=environ["PATH"]))
            with patch.dict(os.environ, environ, clear=True), \
                    patch.object(nk_doctor_checks, "linux_sdl3_gap", return_value=None):
                title_codegen_plan._refuse_missing_build_libraries("host", None, sys.executable)

    @unittest.skipUnless(sys.platform.startswith("linux"),
                         "LINUX_ONLY: the Vulkan probe runs the Linux build's own Make and compiler")
    @patch.dict(os.environ, {"MAKEFLAGS": " -- CC=gcc", "MAKELEVEL": "1"})
    def test_the_real_vulkan_probe_reads_a_translated_linker(self) -> None:
        """binutils prints in the desktop's language. The compiler here is the real one, its words
        put into German unless the caller asks for the C locale, as gettext decides it."""
        with self._loader_stand_in() as environ:
            compiler = Path(environ["VULKAN_SDK"]) / "gcc"
            asked = compiler.with_name("asked")
            compiler.write_text(
                "#!/bin/sh\n"
                f": > '{asked}'\n"
                f"real='{environ.get('CC') or 'gcc'}'\n"
                'if [ "$LC_ALL" = C ] && [ -z "$LANGUAGE" ]; then exec $real "$@"; fi\n'
                "$real \"$@\" 2>&1 | "
                "sed 's/: reference to /: Referenz auf /; s/: definition of /: Definition von /'\n",
                encoding="ascii")
            compiler.chmod(0o755)
            environ.update(CC=str(compiler), LC_ALL="de_DE.UTF-8", LANGUAGE="de", PYTHON=sys.executable)
            self.assertEqual(nk_doctor_checks.linux_vulkan_gaps(environ), (True, True))
            self.assertTrue(asked.exists(), "Make ran another compiler than the one that translates")

    @unittest.skipUnless(sys.platform.startswith("linux"),
                         "LINUX_ONLY: the Vulkan probe runs the Linux build's own Make and compiler")
    def test_the_real_vulkan_probe_needs_no_plain_temporary_folder(self) -> None:
        """#5955: Make refuses a BUILD_ROOT with a space, so a TMPDIR with one refused the build."""
        with self._loader_stand_in() as environ:
            spaced = Path(environ["VULKAN_SDK"]) / "my temporary files"
            spaced.mkdir()
            environ.update(TMPDIR=str(spaced), PYTHON=sys.executable)
            with patch.dict(os.environ, environ, clear=True), patch.object(tempfile, "tempdir", None):
                self.assertEqual(tempfile.gettempdir(), str(spaced))
                self.assertEqual(nk_doctor_checks.linux_vulkan_gaps(environ), (True, True))
                # A library that is really missing is still found missing there.
                environ["LIBS"] = "-lvulkan_nk_5955_absent -lm"
                self.assertEqual(nk_doctor_checks.linux_vulkan_gaps(environ), (True, False))
            self.assertEqual(list(spaced.iterdir()), [])

    @unittest.skipUnless(sys.platform.startswith("linux"),
                         "LINUX_ONLY: the Vulkan probe runs the Linux build's own Make and compiler")
    def test_the_real_vulkan_probe_does_not_call_another_failure_missing(self) -> None:
        """#5955: a Make that stops for a reason of its own, and flags the compiler refuses."""
        with self._loader_stand_in() as environ:
            environ["PYTHON"] = sys.executable
            for change, reason in (
                    ({"BUILD_ROOT": f"{environ['VULKAN_SDK']}/a b"}, "contains a space"),
                    ({"CFLAGS": "--nk-no-such-flag"}, "check the header .*nk-no-such-flag"),
                    ({"CC": "nk-no-such-compiler"}, "^nk-no-such-compiler was not found$")):
                with self.subTest(change=change), \
                        self.assertRaisesRegex(nk_doctor_checks.VulkanProbeUnanswered, reason) as caught:
                    nk_doctor_checks.linux_vulkan_gaps({**environ, **change})
                self.assertEqual((caught.exception.header, caught.exception.library), (True, True))

    @unittest.skipUnless(sys.platform.startswith("linux"),
                         "LINUX_ONLY: the Vulkan probe runs the Linux build's own Make and compiler")
    def test_the_real_vulkan_probe_says_when_it_has_no_right_to_write(self) -> None:
        if os.geteuid() == 0:
            self.skipTest("RUNS_AS_ROOT: root may write to a folder that no one may write to")
        with self._loader_stand_in() as environ:
            locked = Path(environ["VULKAN_SDK"]) / "locked"
            locked.mkdir(mode=0o555)
            with self.assertRaisesRegex(nk_doctor_checks.VulkanProbeUnanswered,
                                        "^the check could not run .*Permission denied"):
                nk_doctor_checks.linux_vulkan_gaps({**environ, "BUILD_ROOT": str(locked)})

    @contextlib.contextmanager
    def _loader_stand_in(self):
        """An environment whose VULKAN_SDK holds a stand-in header and loader library."""
        import shutil

        compiler = os.environ.get("CC") or "gcc"
        if shutil.which("make") is None or shutil.which(compiler) is None:
            self.skipTest("TOOLCHAIN_MISSING: the Vulkan probe needs make and a C compiler")
        with tempfile.TemporaryDirectory(prefix="nk_cli_vulkan_test_") as tmpdir:
            sdk = Path(tmpdir)
            (sdk / "lib").mkdir()
            (sdk / "include" / "vulkan").mkdir(parents=True)
            (sdk / "include" / "vulkan" / "vulkan.h").write_text("/* scratch */\n", encoding="ascii")
            subprocess.run([compiler, "-shared", "-fPIC", "-x", "c", "-", "-o",
                            str(sdk / "lib" / "libvulkan_nk_4053.so")],
                           input="void *vkGetInstanceProcAddr(void *i, const char *n) "
                                 "{ (void)i; (void)n; return 0; }\n", text=True, check=True)
            environ = {name: value for name, value in os.environ.items()
                       if name not in {"PYTHON", "LDFLAGS", "CFLAGS", *_OUTER_MAKE}}
            yield {**environ, "VULKAN_SDK": str(sdk), "LIBS": "-lvulkan_nk_4053 -lm"}

    @unittest.skipUnless(sys.platform.startswith("linux"),
                         "LINUX_ONLY: the Vulkan probe runs the Linux build's own Make and compiler")
    @patch.dict(os.environ, {"MAKEFLAGS": " -- LIBS=-lm", "MAKELEVEL": "1"})
    def test_the_real_vulkan_probe_finds_what_the_builds_flags_find(self) -> None:
        """#4053 with nothing standing in for Make or the compiler. The library and header
        have names no system carries, so every answer is this test's own folders': a loader
        that only an SDK's link folder holds is found (it used to be reported missing), and
        one that no folder of the link line holds is not. Every stand-in loader defines
        vkGetInstanceProcAddr and every other library is empty, as the real ones are."""
        import shlex
        import shutil

        if shutil.which("make") is None or shutil.which(os.environ.get("CC") or "gcc") is None:
            self.skipTest("TOOLCHAIN_MISSING: the Vulkan probe needs make and a C compiler")
        with tempfile.TemporaryDirectory(prefix="nk_cli_vulkan_test_") as tmpdir:
            tmp = Path(tmpdir)
            compiler = os.environ.get("CC") or "gcc"
            entry_point = ("void *vkGetInstanceProcAddr(void *i, const char *n) "
                           "{ (void)i; (void)n; return 0; }\n")

            def shared(path: Path, loader: bool = True) -> None:
                """A shared library at `path`: a stand-in loader, or an empty library."""
                subprocess.run([compiler, "-shared", "-fPIC", "-x", "c", "-", "-o", str(path)],
                               input=entry_point if loader else "", text=True, check=True)

            for sdk, folder in (("sdk-lib", "lib"), ("sdk-Lib", "Lib"), ("elsewhere", "any")):
                (tmp / sdk / folder).mkdir(parents=True)
                shared(tmp / sdk / folder / "libvulkan_nk_4053.so")
            (tmp / "sdk-none").mkdir()
            (tmp / "sdk-lib" / "include" / "vulkan").mkdir(parents=True)
            (tmp / "sdk-lib" / "include" / "vulkan" / "vulkan.h").write_text("/* scratch */\n",
                                                                           encoding="ascii")

            def probe(**variables: str) -> tuple[bool, bool]:
                # -nostdinc still searches header folders supplied through the environment.
                environ = {name: value for name, value in os.environ.items()
                           if name not in {"VULKAN_SDK", "LDFLAGS", "CFLAGS", "LIBS",
                                           "CPATH", "C_INCLUDE_PATH", *_OUTER_MAKE}}
                environ.update({"LIBS": "-lSDL3 -lvulkan_nk_4053 -lm"}, **variables)
                found: tuple[bool, bool] = nk_doctor_checks.linux_vulkan_gaps(environ)
                return found

            # The loader: only what the link line searches counts.
            self.assertFalse(probe()[1])
            self.assertFalse(probe(VULKAN_SDK=str(tmp / "sdk-none"))[1])
            self.assertTrue(probe(VULKAN_SDK=str(tmp / "sdk-lib"))[1])
            self.assertTrue(probe(VULKAN_SDK=str(tmp / "sdk-Lib"))[1])
            self.assertFalse(probe(VULKAN_SDK=str(tmp / "elsewhere"))[1])
            any_folder = tmp / "elsewhere" / "any"
            self.assertTrue(probe(LDFLAGS=f"-L{any_folder}")[1])
            # The title's link line carries CFLAGS too, and with them any search folder.
            self.assertTrue(probe(CFLAGS=f"-L{any_folder}")[1])
            # LIBS carries its own search folders (#4097 review of e0c6e81f1): each stays with
            # the library it finds, in every spelling the compiler takes.
            for libs in (f"-lSDL3 -L{any_folder} -lvulkan_nk_4053 -lm",
                         f"-L \"{any_folder}\" -l vulkan_nk_4053",
                         f"-Wl,-L,{any_folder} -lvulkan_nk_4053"):
                with self.subTest(libs=libs):
                    self.assertTrue(probe(LIBS=libs)[1])
            # A Vulkan library named by its file is linked as named, not left out.
            library = any_folder / "libvulkan_nk_4053.so"
            self.assertFalse(probe(LIBS="-l:libvulkan_nk_4053.so")[1])
            self.assertTrue(probe(LIBS="-l:libvulkan_nk_4053.so", LDFLAGS=f"-L{any_folder}")[1])
            self.assertTrue(probe(LIBS=f"-lSDL3 '{library}' -lm")[1])
            self.assertFalse(probe(LIBS=f"-lSDL3 {tmp / 'sdk-none' / 'libvulkan_nk_4053.so'}")[1])
            # The other libraries of the link are not the loader: missing here, they are left
            # out, whichever way they are spelled.
            absent = tmp / "sdk-none" / "libnk_absent_4053.so"
            self.assertTrue(probe(LIBS=f"-lnk_absent_4053 -l nk_absent_4053 {absent} \"{absent}\" "
                                       f"-l:libnk_absent_4053.so -L{any_folder} "
                                       "-lvulkan_nk_4053")[1])
            # Folders and files whose names hold a space (#4097 review of 7e25ff98c): the probe
            # reads LIBS as the link line's shell does, so a quoted or escaped path is one
            # argument, kept or left out whole. A left-out fragment of one used to leave an
            # unterminated quote, the recipe printed no answer, and the loader counted as found.
            spaced = tmp / "dir with space"
            spaced.mkdir()
            for name in ("libnk_helper_4097.so", "libvulkan_nk_4053.so", "libvulkan nk 4097.so"):
                shared(spaced / name, loader=name != "libnk_helper_4097.so")

            def spellings(path: Path) -> tuple[str, ...]:
                text = str(path)
                return (f'"{text}"', f"'{text}'", text.replace(" ", "\\ "))

            for helper in spellings(spaced / "libnk_helper_4097.so"):
                with self.subTest(helper=helper):
                    self.assertFalse(probe(LIBS=f"-lSDL3 -lvulkan_nk_4053 {helper} -lm")[1])
                    self.assertTrue(probe(LIBS=f"-lSDL3 -lvulkan_nk_4053 {helper} -lm",
                                          LDFLAGS=f"-L{any_folder}")[1])
            for folder in spellings(spaced):
                with self.subTest(folder=folder):
                    self.assertTrue(probe(LIBS=f"-L {folder} -lvulkan_nk_4053")[1])
                    self.assertTrue(probe(LIBS=f"-L{folder} -lvulkan_nk_4053")[1])
                    self.assertTrue(probe(LIBS=f"-L{folder} '-l:libvulkan nk 4097.so'")[1])
                    self.assertTrue(probe(LIBS=f"-L{folder} \"-l:libnk absent 4097.so\" "
                                               "-l nk_absent_4053 -lvulkan_nk_4053")[1])
            self.assertFalse(probe(LIBS="'-l:libvulkan nk 4097.so'")[1])
            for vulkan in spellings(spaced / "libvulkan_nk_4053.so"):
                with self.subTest(vulkan=vulkan):
                    self.assertTrue(probe(LIBS=f"-lSDL3 {vulkan} -lm")[1])
            for vulkan in spellings(tmp / "no such" / "libvulkan_nk_4053.so"):
                with self.subTest(vulkan=vulkan):
                    self.assertFalse(probe(LIBS=f"-lSDL3 {vulkan} -lm")[1])
            # A separate -L folder below one whose name holds ".so." (#4097 review of
            # f1a48886f): its operand is the link line's, so the absent loader after it is
            # still missing, as with a plain name.
            for ancestor in ("libgraphics.so.p", "simple"):
                (tmp / ancestor / "sdk").mkdir(parents=True)
                with self.subTest(ancestor=ancestor):
                    self.assertFalse(probe(LIBS=f"-L \"{tmp / ancestor / 'sdk'}\" "
                                                "-lvulkan_nk_4097_absent")[1])
            # Positive evidence only (#4097 review of fe33fd335): the loader is found when a
            # file of the link defines its entry point, never because a link succeeded. A link
            # with no loader at all is missing, even when it succeeds: plain, with an empty
            # LDFLAGS, and under each flag that makes an unresolved symbol legal.
            self.assertFalse(probe(LIBS="-lm")[1])
            self.assertFalse(probe(LIBS="-lm", LDFLAGS="")[1])
            for lenient in ("-Wl,--unresolved-symbols=ignore-all", "-Wl,--warn-unresolved-symbols",
                            "-Wl,-z,undefs", "-Wl,--allow-shlib-undefined"):
                with self.subTest(lenient=lenient):
                    self.assertFalse(probe(LIBS="-lm", LDFLAGS=lenient)[1])
                    self.assertTrue(probe(LDFLAGS=f"{lenient} -Wl,--as-needed -L{any_folder}")[1])
            # A static loader counts as a shared one does; an empty library named like the
            # loader does not.
            static = tmp / "static"
            static.mkdir()
            subprocess.run([compiler, "-c", "-x", "c", "-", "-o", str(static / "entry.o")],
                           input=entry_point, text=True, check=True)
            subprocess.run(["ar", "rcs", str(static / "libvulkan_nk_static.a"),
                            str(static / "entry.o")], check=True)
            shared(static / "libvulkan_nk_hollow.so", loader=False)
            self.assertTrue(probe(LIBS=f"-L{static} -lvulkan_nk_static")[1])
            self.assertFalse(probe(LIBS=f"-L{static} -lvulkan_nk_hollow")[1])
            # A library of the link's own that defines the entry point is what the title links
            # to, so it counts; a Vulkan library the link names and cannot find still does not.
            shared(static / "libnk_shim_4097.so")
            self.assertTrue(probe(LIBS=f"-L{static} -lnk_shim_4097")[1])
            self.assertFalse(probe(LIBS=f"-L{static} -lnk_shim_4097 -lvulkan_nk_4097_absent")[1])
            # No answer is never "found": a LIBS the shell cannot parse, a link that stops
            # before it resolves a symbol, or one where another library is missing and nothing
            # defines the entry point (GNU ld then reports the missing library and no undefined
            # reference, so the loader's absence is not shown) is named instead.
            for libs, ldflags, reason in (
                    ("-lvulkan_nk_4053 \"unterminated", f"-L{any_folder}",
                     "did not run the link check"),
                    ("-lvulkan_nk_4053", f"-L{any_folder} -Wl,--nk-no-such-option",
                     "the test link gave no answer.*nk-no-such-option"),
                    ("-lnk_absent_only_4097", f"-L{any_folder}",
                     "the test link gave no answer.*cannot find -lnk_absent_only_4097")):
                with self.subTest(libs=libs, ldflags=ldflags), self.assertRaisesRegex(
                        nk_doctor_checks.VulkanProbeUnanswered, reason):
                    probe(LIBS=libs, LDFLAGS=ldflags)
            # A sweep of folder and file names built from the pieces that fooled spelling
            # rules (.so, .so.N, .a, -l, -L, =, spaces, both quotes): in every spelling the shell
            # takes, the answer is whether the loader is really in the folder the link names.
            pieces = ("libx.so.p", "y.a", "-lz", "-L w", "k=v", "sp ace", "q'uote", 'd"q', "lib.so")
            for index, piece in enumerate(pieces):
                sweep_folder = tmp / "sweep" / f"{index}{piece}"
                sweep_folder.mkdir(parents=True)
                present = index % 2 == 0
                if present:
                    shared(sweep_folder / "libvulkan_nk_4053.so")
                sweep_helper = sweep_folder / f"lib{piece}.so"
                shared(sweep_helper, loader=False)
                quoted = shlex.quote(str(sweep_folder))
                for libs in (f"-L {quoted} -lvulkan_nk_4053 {shlex.quote(str(sweep_helper))}",
                             f"-L{quoted} {shlex.quote(str(sweep_helper))} -lvulkan_nk_4053",
                             shlex.quote(str(sweep_folder / "libvulkan_nk_4053.so"))):
                    with self.subTest(sweep=libs, present=present):
                        self.assertEqual(probe(LIBS=libs)[1], present)
            # SDL3's folders from pkg-config are on the link line (SDL3_LDFLAGS in LDFLAGS),
            # so a loader that only they hold is found.
            if shutil.which("pkg-config") is not None:
                prefix = tmp / "sdl3-prefix"
                (prefix / "lib").mkdir(parents=True)
                (prefix / "include" / "SDL3").mkdir(parents=True)
                shared(prefix / "lib" / "libvulkan_nk_4053.so")
                (tmp / "pc").mkdir()
                (tmp / "pc" / "sdl3.pc").write_text(
                    f"prefix={prefix}\nlibdir=${{prefix}}/lib\nincludedir=${{prefix}}/include\n\n"
                    "Name: sdl3\nDescription: scratch\nVersion: 3.2.0\n"
                    "Libs: -L${libdir} -lSDL3\nCflags: -I${includedir}\n", encoding="ascii")
                self.assertTrue(probe(PKG_CONFIG_PATH=str(tmp / "pc"), SDL3_DIR="", SDL3_PATH="")[1])
            # The header: only what the compile line searches counts.
            self.assertFalse(probe(CFLAGS="-nostdinc")[0])
            self.assertTrue(probe(CFLAGS=f"-nostdinc -I{tmp / 'sdk-lib' / 'include'}")[0])
            # A link that names no Vulkan library has no loader (#4097 review of fe33fd335).
            self.assertFalse(probe(LIBS="-lm", CFLAGS=f"-nostdinc -I{tmp / 'sdk-lib' / 'include'}")[1])

    def test_progress_json_to_file(self) -> None:
        """Verify --progress-json <file> writes JSON lines to a file."""
        with tempfile.TemporaryDirectory(prefix="nk_cli_prog_test_") as tmpdir:
            user_root = Path(tmpdir)
            progress_file = user_root / "progress.jsonl"
            log_file = user_root / "build.log"
            cmd = [
                sys.executable,
                str(CLI_PATH),
                "build-package",
                "TEST99999",
                "--user-data-root",
                str(user_root),
                "--progress-json",
                str(progress_file),
                "--log-file",
                str(log_file),
            ]
            proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
            self.assertNotEqual(proc.returncode, 0)
            self.assertTrue(progress_file.is_file(), "Progress file was not created")
            lines = [line.strip() for line in progress_file.read_text(encoding="utf-8").splitlines() if line.strip()]
            self.assertGreaterEqual(len(lines), 1)
            events = [json.loads(line) for line in lines]
            self.assertEqual(events[-1]["status"], "FAIL")
            self.assertTrue(log_file.is_file(), "Log file was not created")
            log_content = log_file.read_text(encoding="utf-8")
            self.assertIn("preflight", log_content)

    def test_human_output_unchanged_when_no_progress_flag(self) -> None:
        """Verify human output is printed when --progress-json is omitted."""
        with tempfile.TemporaryDirectory(prefix="nk_cli_prog_test_") as tmpdir:
            user_root = Path(tmpdir)
            cmd = [
                sys.executable,
                str(CLI_PATH),
                "build-package",
                "TEST99999",
                "--user-data-root",
                str(user_root),
            ]
            proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
            self.assertNotEqual(proc.returncode, 0)
            # The refusal is human text on stderr; an empty stream would pass the JSON check below.
            self.assertIn("Package build refused", proc.stderr)
            # Neither stream carries a progress JSON object.
            for line in proc.stdout.splitlines() + proc.stderr.splitlines():
                try:
                    parsed = json.loads(line)
                except json.JSONDecodeError:
                    continue
                self.assertNotIsInstance(parsed, dict, f"JSON object without --progress-json: {line!r}")

    def test_progress_json_reports_boundary_on_encrypted_iso(self) -> None:
        """Verify --progress-json reports the fail-closed boundary and issue #295 for encrypted ISO."""
        from test_iso_parity import build_psp_container, create_test_iso_with_executables

        with tempfile.TemporaryDirectory(prefix="nk_cli_prog_boundary_") as tmpdir:
            user_root = Path(tmpdir)
            iso_path = user_root / "encrypted.iso"
            create_test_iso_with_executables(
                iso_path, build_psp_container(), disc_id="ULUS99998"
            )
            library = {
                "schema_version": 1,
                "games": [{
                    "disc_id": "ULUS99998",
                    "title_id": "experimental-ulus99998",
                    "iso_path": str(iso_path),
                    "selected_executable": "EBOOT.BIN",
                    "is_experimental": True,
                }],
            }
            (user_root / "library.json").write_text(json.dumps(library), encoding="utf-8")
            cmd = [
                sys.executable,
                str(CLI_PATH),
                "build-package",
                "ULUS99998",
                "--user-data-root",
                str(user_root),
                "--progress-json",
            ]
            proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
            self.assertNotEqual(proc.returncode, 0)
            lines = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
            self.assertGreaterEqual(len(lines), 1)
            events = [json.loads(line) for line in lines]
            fail_event = events[-1]
            self.assertEqual(fail_event["status"], "FAIL")
            # The command-line build decrypts nothing: an encrypted executable with no
            # decrypted copy fails closed by name and points at the player's disc check.
            self.assertIn("ENCRYPTED_EXECUTABLE", fail_event["message"])
            self.assertIn("The player decrypts it from your own disc", fail_event["message"])
            self.assertNotRegex(fail_event["message"], r"#[0-9]+")


class NkCliVramTests(unittest.TestCase):
    @staticmethod
    def _read_png(path: Path) -> tuple[int, int, list[tuple[int, int, int, int]]]:
        payload = path.read_bytes()
        if payload[:8] != b"\x89PNG\r\n\x1a\n":
            raise AssertionError("output is not a PNG")
        offset = 8
        compressed = bytearray()
        width = height = 0
        while offset < len(payload):
            size = struct.unpack_from(">I", payload, offset)[0]
            kind = payload[offset + 4:offset + 8]
            content = payload[offset + 8:offset + 8 + size]
            offset += 12 + size
            if kind == b"IHDR":
                width, height, depth, color, *_ = struct.unpack(">IIBBBBB", content)
                if depth != 8 or color != 6:
                    raise AssertionError("output PNG is not RGBA8")
            elif kind == b"IDAT":
                compressed.extend(content)
            elif kind == b"IEND":
                break
        raw = zlib.decompress(compressed)
        row_bytes = width * 4
        pixels: list[Any] = []
        for y in range(height):
            row = raw[y * (row_bytes + 1):(y + 1) * (row_bytes + 1)]
            if row[0] != 0:
                raise AssertionError("test PNG writer used an unsupported PNG filter")
            pixels.extend(tuple(row[i:i + 4]) for i in range(1, len(row), 4))
        return width, height, pixels

    def _make_fixture(self, root: Path) -> tuple[Path, dict[str, list[tuple[int, int, int, int]]]]:
        image = bytearray(2 * 1024 * 1024)
        surfaces = []
        expected = {}

        def add(name: str, offset: int, width: int, height: int, stride: int,
                fmt: str, pixels, *, swizzled=False, kind="texture"):
            surfaces.append({
                "name": name, "kind": kind, "addr": hex(0x04000000 + offset),
                "width": width, "height": height, "stride": stride,
                "format": fmt, "format_code": {
                    "5650": 0, "5551": 1, "4444": 2, "8888": 3,
                    "CLUT4": 4, "CLUT8": 5, "DXT1": 8, "DXT3": 9,
                    "DXT5": 10, "DEPTH16": 11,
                }[fmt], "swizzled": swizzled,
            })
            expected[name] = pixels

        struct.pack_into("<HHH", image, 0, 0x001F, 0xFC00, 0xF0F0)
        image[6:10] = bytes((17, 34, 51, 255))
        add("color5650", 0, 1, 1, 1, "5650", [(255, 0, 0, 255)], kind="color")
        add("color5551", 2, 1, 1, 1, "5551", [(0, 0, 255, 255)], kind="color")
        add("color4444", 4, 1, 1, 1, "4444", [(0, 255, 0, 255)], kind="color")
        add("color8888", 6, 1, 1, 1, "8888", [(17, 34, 51, 255)], kind="color")

        palette = struct.pack("<HHHH", 0x001F, 0x07E0, 0xF800, 0xFFFF)
        image[12:14] = bytes((0x10, 0x00))
        image[14:16] = bytes((1, 0))
        add("indexed4", 12, 2, 1, 2, "CLUT4", [(255, 0, 0, 255), (0, 255, 0, 255)])
        add("indexed8", 14, 2, 1, 2, "CLUT8", [(0, 255, 0, 255), (255, 0, 0, 255)])

        # A DXT endpoint holds red in its high bits and expands with zeros; DXT3 alpha 15 is 240.
        image[32:40] = bytes((0, 0, 0, 0, 0, 0xF8, 0xE0, 0x07))
        add("dxt1", 32, 4, 4, 4, "DXT1", [(248, 0, 0, 255)] * 16)
        image[40:48] = bytes((0, 0, 0, 0, 0, 0xF8, 0xE0, 0x07))
        image[48:56] = bytes((0xFF,) * 8)
        add("dxt3", 40, 4, 4, 4, "DXT3", [(248, 0, 0, 240)] * 16)
        image[56:64] = bytes((0, 0, 0, 0, 0, 0xF8, 0xE0, 0x07))
        image[70:72] = bytes((255, 0))
        add("dxt5", 56, 4, 4, 4, "DXT5", [(248, 0, 0, 255)] * 16)
        struct.pack_into("<HH", image, 80, 0x001F, 0x07E0)
        struct.pack_into("<HH", image, 96, 0xF800, 0xFFFF)
        add("swizzled", 80, 2, 2, 8, "5650", [
            (255, 0, 0, 255), (0, 255, 0, 255),
            (0, 0, 255, 255), (255, 255, 255, 255),
        ], swizzled=True)
        # The GE stores depth pixel (x, y) at (base + 2 * (y * stride + x)) ^ 0x2040
        # (PSP-VRAM-MIRROR-001); the linear address holds another value, which a decoder that
        # read depth linearly would show.
        struct.pack_into("<H", image, 112 ^ 0x2040, 0x7F00)
        struct.pack_into("<H", image, 112, 0xFF00)
        add("depth", 112, 1, 1, 1, "DEPTH16", [(127, 127, 127, 255)], kind="depth")
        # PSP-GE-DEPTHMAP-001 puts 8888 pixel 16 at offset 0x2000.
        struct.pack_into("<H", image, 0x2000, 0xAB00)
        add("depth8888", 32, 1, 1, 1, "DEPTH16", [(171, 171, 171, 255)], kind="depth")
        surfaces[-1]["depth_8888"] = True
        palette_hex = palette.hex()
        surfaces.append({
            "name": "clut_preview", "kind": "palette", "addr": "0x04000000",
            "width": 4, "height": 1, "stride": 4, "format": "5650",
            "format_code": 0, "swizzled": False, "data_hex": palette_hex,
        })
        expected["clut_preview"] = [
            (255, 0, 0, 255), (0, 255, 0, 255),
            (0, 0, 255, 255), (255, 255, 255, 255),
        ]
        image_path = root / "vram_12.bin"
        image_path.write_bytes(image)
        sidecar_path = root / "vram_12.json"
        sidecar_path.write_text(json.dumps({
            "schema": "nakagawa-vram-dump-v1", "vblank": 12,
            "vram": {"base": "0x04000000", "size_bytes": len(image),
                     "image_file": image_path.name},
            "texture_levels": [],
            "clut": {"addr": "0x04000000", "size_bytes": len(palette),
                     "stride": 4, "format": "5650", "format_code": 0,
                     "format_word": "0x0000ff00", "swizzled": False,
                     "loaded_data_hex": (palette + bytes(2048 - len(palette))).hex()},
            "surfaces": surfaces,
        }), encoding="utf-8")
        expected["dxt1"] = [(248, 0, 0, 255)] * 16
        expected["dxt3"] = [(248, 0, 0, 240)] * 16
        expected["dxt5"] = [(248, 0, 0, 255)] * 16
        return sidecar_path, expected

    def test_vram_sidecar_decodes_supported_formats_to_expected_png_pixels(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk_cli_vram_fixture_") as temp:
            root = Path(temp)
            sidecar, expected = self._make_fixture(root)
            output = root / "png"
            process = subprocess.run(
                [sys.executable, str(CLI_PATH), "vram", "--from-sidecar", str(sidecar),
                 "--out-dir", str(output)],
                cwd=ROOT, capture_output=True, text=True,
            )
            self.assertEqual(process.returncode, 0, process.stdout + process.stderr)
            for name, expected_pixels in expected.items():
                with self.subTest(surface=name):
                    width, height, pixels = self._read_png(output / f"{name}.png")
                    self.assertEqual(len(pixels), width * height)
                    self.assertEqual(pixels, expected_pixels)

    def test_one_undecodable_surface_does_not_abandon_the_rest(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk_cli_vram_partial_") as temp:
            root = Path(temp)
            sidecar, _expected = self._make_fixture(root)
            document = json.loads(sidecar.read_text(encoding="utf-8"))
            good = next(item for item in document["surfaces"] if item["format_code"] == 0)
            # In VRAM at its base, but the extent leaves the captured 2 MiB span.
            bad = dict(good, name="runs_off_the_end", addr="0x041ffff0", width=64,
                       height=64, stride=64)
            document["surfaces"] = [bad, good]
            sidecar.write_text(json.dumps(document), encoding="utf-8")
            output = root / "png-partial"
            process = subprocess.run(
                [sys.executable, str(CLI_PATH), "vram", "--from-sidecar", str(sidecar),
                 "--out-dir", str(output)],
                cwd=ROOT, capture_output=True, text=True,
            )
            self.assertEqual(process.returncode, 0, process.stdout + process.stderr)
            self.assertIn("VRAM_SURFACE_UNAVAILABLE name=runs_off_the_end", process.stderr)
            self.assertIn("VRAM_EXPORT_PARTIAL exported=1 unavailable=1", process.stderr)
            self.assertTrue((output / f"{good['name']}.png").is_file())
            self.assertFalse((output / "runs_off_the_end.png").exists())
            # Nothing decodable at all is still a failure.
            document["surfaces"] = [bad]
            sidecar.write_text(json.dumps(document), encoding="utf-8")
            process = subprocess.run(
                [sys.executable, str(CLI_PATH), "vram", "--from-sidecar", str(sidecar),
                 "--out-dir", str(root / "png-none")],
                cwd=ROOT, capture_output=True, text=True,
            )
            self.assertNotEqual(process.returncode, 0)

    def _vram_export(self, sidecar: Path, output: Path) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, str(CLI_PATH), "vram", "--from-sidecar", str(sidecar),
             "--out-dir", str(output)],
            cwd=ROOT, capture_output=True, text=True,
        )

    def test_one_oversized_surface_does_not_abandon_the_rest(self) -> None:
        # The runtime lists texture levels from live GE state: a stale TEXSIZE nibble of
        # 13 gives a width of 8192, and a texture format nibble of 12 or more is no format.
        with tempfile.TemporaryDirectory(prefix="nk_cli_vram_oversized_") as temp:
            root = Path(temp)
            sidecar, _expected = self._make_fixture(root)
            document = json.loads(sidecar.read_text(encoding="utf-8"))
            good = next(item for item in document["surfaces"] if item["format_code"] == 0)
            wide = dict(good, name="texture_level_1", width=8192, height=1, stride=8192)
            no_format = dict(good, name="texture_level_2", format_code=13)
            document["surfaces"] = [wide, no_format, good]
            sidecar.write_text(json.dumps(document), encoding="utf-8")
            output = root / "png-oversized"
            process = self._vram_export(sidecar, output)
            self.assertEqual(process.returncode, 0, process.stdout + process.stderr)
            self.assertIn("VRAM_SURFACE_UNAVAILABLE name=texture_level_1 "
                          "reason=unsupported_dimensions", process.stderr)
            self.assertIn("VRAM_SURFACE_UNAVAILABLE name=texture_level_2 "
                          "reason=unsupported_dimensions", process.stderr)
            self.assertIn("VRAM_EXPORT_PARTIAL exported=1 unavailable=2", process.stderr)
            self.assertTrue((output / f"{good['name']}.png").is_file())
            self.assertFalse((output / "texture_level_1.png").exists())

    def test_a_clut_field_of_the_wrong_type_is_a_named_failure_not_a_traceback(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk_cli_vram_clut_type_") as temp:
            root = Path(temp)
            sidecar, _expected = self._make_fixture(root)
            document = json.loads(sidecar.read_text(encoding="utf-8"))
            document["surfaces"] = [item for item in document["surfaces"]
                                    if item["name"] == "indexed8"]
            document["clut"]["loaded_data_hex"] = ""
            outputs = {}
            # An integer address reads as the same address its hex string names.
            for label, address in (("string", "0x04000000"), ("integer", 0x04000000)):
                document["clut"]["addr"] = address
                sidecar.write_text(json.dumps(document), encoding="utf-8")
                process = self._vram_export(sidecar, root / label)
                self.assertEqual(process.returncode, 0, process.stdout + process.stderr)
                outputs[label] = (root / label / "indexed8.png").read_bytes()
            self.assertEqual(outputs["integer"], outputs["string"])
            # Neither a string nor an integer: the export fails by name.
            for field, value in (("addr", [4096]), ("loaded_data_hex", 7)):
                with self.subTest(field=field):
                    broken = json.loads(json.dumps(document))
                    broken["clut"]["addr"] = "0x04000000"
                    broken["clut"][field] = value
                    sidecar.write_text(json.dumps(broken), encoding="utf-8")
                    process = self._vram_export(sidecar, root / f"broken-{field}")
                    self.assertEqual(process.returncode, 1, process.stdout + process.stderr)
                    self.assertIn("VRAM_PNG status=FAIL", process.stderr)
                    self.assertNotIn("Traceback", process.stderr)
            # A palette surface whose bytes are not a hex string fails the same way.
            palette = json.loads(json.dumps(document))
            palette["surfaces"] = [{
                "name": "clut_preview", "kind": "palette", "addr": "0x04000000",
                "width": 4, "height": 1, "stride": 4, "format_code": 0, "data_hex": 5,
            }]
            sidecar.write_text(json.dumps(palette), encoding="utf-8")
            process = self._vram_export(sidecar, root / "broken-palette")
            self.assertEqual(process.returncode, 1, process.stdout + process.stderr)
            self.assertIn("VRAM_PNG status=FAIL", process.stderr)
            self.assertNotIn("Traceback", process.stderr)

    def test_depth_surface_declares_the_screen_width_not_the_stride(self) -> None:
        source = (ROOT / "src" / "rt" / "ge.c").read_text(encoding="utf-8")
        header = source.index('"\\"depth_buffer\\":{')
        self.assertIn('\\"width\\":480,', source[header:header + 120])
        call = source.index('"depth_buffer", "depth",')
        self.assertIn("depth_addr = ge_vram_view_fold(ge.zbp)", source)
        self.assertIn("depth_addr, 480u, 272u,", source[call:call + 120])

    def test_vram_capture_is_gated_on_a_presented_frame(self) -> None:
        # #3650: the presenter can decline a frame after every check the display makes, so a
        # capture is written only on its answer. hle-thread-selftest --vramdump-present runs it.
        source = hle_sources.text()
        start = source.index("static void vramdump_after_present(")
        body = source[start:source.index("\n}\n", start)]
        self.assertIn("if (!s_vramdump_count || !fb || !presented) return;", body)
        self.assertEqual(source.count("vramdump_after_present(s_vcount, &s_display_active, "
                                      "display_present_active(1));"), 2)

    def test_posix_feature_macro_is_scoped_to_the_decoder_build(self) -> None:
        source = (ROOT / "src" / "rt" / "ge.c").read_text(encoding="utf-8")
        macro = source.index("#define _POSIX_C_SOURCE")
        self.assertIn("defined(SR_GE_VRAM_DECODER_CLI)", source[macro - 140:macro])

    def test_vram_direct_export_decodes_one_linear_surface(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk_cli_vram_direct_") as temp:
            root = Path(temp)
            sidecar, _expected = self._make_fixture(root)
            output = root / "single.png"
            process = subprocess.run(
                [sys.executable, str(CLI_PATH), "vram", str(sidecar.with_name("vram_12.bin")),
                 "--addr", "0x04000000", "--width", "1", "--height", "1",
                 "--stride", "1", "--format", "5650", "--output", str(output)],
                cwd=ROOT, capture_output=True, text=True,
            )
            self.assertEqual(process.returncode, 0, process.stdout + process.stderr)
            self.assertEqual(self._read_png(output)[2], [(255, 0, 0, 255)])

    def test_vram_clut_past_the_image_end_is_refused_not_wrapped(self) -> None:
        # A CLUT read from the image must lie in it: 256 16-bit entries at 0x041fff00 need 512
        # bytes and only 256 remain. Before, the copy wrapped to the image's start and the
        # export passed with a palette from the wrong bytes. 16 entries at 0x041fffe0 fit.
        with tempfile.TemporaryDirectory(prefix="nk_cli_vram_clut_end_") as temp:
            root = Path(temp)
            image = bytearray(2 * 1024 * 1024)
            struct.pack_into("<H", image, 0, 0x001F)            # wrapped entry 128: red
            struct.pack_into("<H", image, 0x1FFFE0, 0x07E0)     # last 32 bytes, entry 0: green
            image_path = root / "vram.bin"
            image_path.write_bytes(image)

            def export(addr: str, fmt: str, clut_addr: str, clut_format: str, name: str):
                return subprocess.run(
                    [sys.executable, str(CLI_PATH), "vram", str(image_path),
                     "--addr", addr, "--width", "1", "--height", "1", "--stride", "4",
                     "--format", fmt, "--clut-addr", clut_addr, "--clut-format", clut_format,
                     "--output", str(root / name)],
                    cwd=ROOT, capture_output=True, text=True,
                )

            # CLUT8 texel 0x80 at 0x04000100; the palette's entry 128 is 256 bytes past the end.
            image[0x100] = 0x80
            image_path.write_bytes(image)
            refused = export("0x04000100", "CLUT8", "0x041fff00", "0xff00", "past.png")
            self.assertNotEqual(refused.returncode, 0, refused.stdout + refused.stderr)
            self.assertIn("read outside the captured 2 MiB VRAM image", refused.stderr)
            self.assertFalse((root / "past.png").exists())

            fits = export("0x04000200", "CLUT4", "0x041fffe0", "0x0f00", "fits.png")
            self.assertEqual(fits.returncode, 0, fits.stdout + fits.stderr)
            self.assertEqual(self._read_png(root / "fits.png")[2], [(0, 255, 0, 255)])

    def test_vram_linear_extent_uses_the_decoder_row_pitch(self) -> None:
        # The decoder reads a linear surface in whole 16-byte rows (ge_tex_row_bytes): a 2-texel
        # 5650 stride is an 8-texel pitch. At 0x041ffff8, 2x2 needs 8 bytes at the raw stride but
        # 20 at the decoder's pitch, so row 1 starts at 0x04200008, past the image. Before, the
        # check used the raw stride, the read went through the swizzled 0x042 mirror into the
        # image's start and the export passed with the wrong pixels. At 0x041fffe0 it fits.
        with tempfile.TemporaryDirectory(prefix="nk_cli_vram_pitch_") as temp:
            root = Path(temp)
            image = bytearray(2 * 1024 * 1024)
            struct.pack_into("<HH", image, 0x1FFFF0, 0x001F, 0x001F)   # row 1 at 0x041ffff0
            image_path = root / "vram.bin"
            image_path.write_bytes(image)

            def export(addr: str, name: str):
                return subprocess.run(
                    [sys.executable, str(CLI_PATH), "vram", str(image_path),
                     "--addr", addr, "--width", "2", "--height", "2", "--stride", "2",
                     "--format", "5650", "--output", str(root / name)],
                    cwd=ROOT, capture_output=True, text=True,
                )

            refused = export("0x041ffff8", "past.png")
            self.assertNotEqual(refused.returncode, 0, refused.stdout + refused.stderr)
            self.assertIn("crosses the captured VRAM boundary", refused.stderr)
            self.assertFalse((root / "past.png").exists())

            fits = export("0x041fffe0", "fits.png")
            self.assertEqual(fits.returncode, 0, fits.stdout + fits.stderr)
            self.assertEqual(self._read_png(root / "fits.png")[2],
                             [(0, 0, 0, 255)] * 2 + [(255, 0, 0, 255)] * 2)

    def test_vram_huge_stride_is_refused_not_wrapped(self) -> None:
        # Row 1 of a DEPTH16 surface with stride 0x80000000 lies 4 GiB past row 0. Before, the
        # 32-bit address wrapped back to row 0, every read stayed in the image and the export
        # passed with row 0 twice. No GE buffer is wider than 4096 pixels, so the metadata is
        # refused; a CLUT format with the same stride is refused the same way.
        with tempfile.TemporaryDirectory(prefix="nk_cli_vram_stride_") as temp:
            root = Path(temp)
            image_path = root / "vram.bin"
            image_path.write_bytes(bytes(2 * 1024 * 1024))
            for fmt, clut in (("DEPTH16", []),
                              ("CLUT8", ["--clut-addr", "0x04100000", "--clut-format", "0xff00"])):
                output = root / f"{fmt}.png"
                refused = subprocess.run(
                    [sys.executable, str(CLI_PATH), "vram", str(image_path),
                     "--addr", "0x04000000", "--width", "1", "--height", "2",
                     "--stride", str(0x80000000), "--format", fmt, *clut,
                     "--output", str(output)],
                    cwd=ROOT, capture_output=True, text=True,
                )
                self.assertNotEqual(refused.returncode, 0, refused.stdout + refused.stderr)
                self.assertIn("rejected out-of-range", refused.stderr)
                self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()
