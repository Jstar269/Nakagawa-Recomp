# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from __future__ import annotations

import contextlib
import hashlib
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest
from types import SimpleNamespace
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import pspdev_probe


class _Reader(io.BytesIO):
    """A stream that stays readable after its ``with`` block, so the test can read its position."""

    def __exit__(self, *exc_info):
        return False


class ProbeTests(unittest.TestCase):
    def test_probe_executable_records_hash_and_bounded_output_without_path(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "psp-gcc"
            exe.write_bytes(b"synthetic executable")

            def runner(command, **kwargs):
                self.assertFalse(kwargs["shell"])
                self.assertEqual(command[0], str(exe.resolve()))
                return subprocess.CompletedProcess(
                    command,
                    0,
                    stdout=b"psp-gcc synthetic 1.0\r\n",
                    stderr=b"",
                )

            result = pspdev_probe.probe_executable(
                "psp-gcc", exe, ("--version",), runner=runner
            )
            self.assertEqual(result["status"], "ok")
            self.assertEqual(
                result["binary_sha256"],
                hashlib.sha256(b"synthetic executable").hexdigest(),
            )
            self.assertEqual(result["stdout"], "psp-gcc synthetic 1.0\n")
            self.assertNotIn("path", result)
            self.assertEqual(result["resolved_name"], "psp-gcc")

    def test_version_output_paths_are_redacted_by_default(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "psp-config"
            exe.write_bytes(b"x")

            def runner(command, **kwargs):
                return subprocess.CompletedProcess(
                    command,
                    0,
                    stdout=(
                        str(exe.parent) + "\n" + "C:" + r"\Users\Example\pspdev" + "\n"
                    ).encode(),
                    stderr=b"",
                )

            result = pspdev_probe.probe_executable(
                "psp-config", exe, ("--pspsdk-path",), runner=runner
            )
            self.assertNotIn(str(exe.parent), result["stdout"])
            self.assertNotIn("Users", result["stdout"])
            self.assertIn("<redacted-path>", result["stdout"])

    def test_paths_with_spaces_are_redacted_whole(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "psp-config"
            exe.write_bytes(b"x")
            lines = (
                # Assembled so the source text holds no literal local path (publication audit).
                "C:/" + "Users/Jane Doe/pspdev/psp/sdk",
                "C:" + r"\Users\Jane Doe\pspdev\bin\psp-gcc.exe: usage",
                "\\\\" + r"server\share\Jane Doe\pspdev",
                "/" + "home/Jane Doe/pspdev/psp/sdk",
            )

            def runner(command, **kwargs):
                return subprocess.CompletedProcess(
                    command, 0, stdout="\n".join(lines).encode() + b"\n", stderr=b""
                )

            result = pspdev_probe.probe_executable(
                "psp-config", exe, ("--pspsdk-path",), runner=runner
            )
            self.assertNotIn("Doe", result["stdout"])
            self.assertNotIn("pspdev", result["stdout"])
            self.assertEqual(result["stdout"], "<redacted-path>\n" * len(lines))
            # An unsalted hash of a profile path can be reversed by guessing the user name.
            self.assertNotIn("path_sha256", result)

    def test_include_paths_is_explicit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "psp-ld"
            exe.write_bytes(b"x")

            def runner(command, **kwargs):
                return subprocess.CompletedProcess(
                    command, 0, stdout=b"", stderr=b""
                )

            result = pspdev_probe.probe_executable(
                "psp-ld",
                exe,
                ("--version",),
                include_paths=True,
                runner=runner,
            )
            self.assertEqual(result["path"], str(exe.resolve()))

    def test_output_is_capped_and_marked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "tool"
            exe.write_bytes(b"x")

            def runner(command, **kwargs):
                return subprocess.CompletedProcess(
                    command,
                    1,
                    stdout=b"A" * (pspdev_probe.MAX_OUTPUT_BYTES + 100),
                    stderr=b"B" * (pspdev_probe.MAX_OUTPUT_BYTES + 200),
                )

            result = pspdev_probe.probe_executable(
                "tool", exe, (), runner=runner
            )
            self.assertEqual(result["status"], "nonzero")
            self.assertTrue(result["stdout_truncated"])
            self.assertTrue(result["stderr_truncated"])
            self.assertEqual(len(result["stdout"]), pspdev_probe.MAX_OUTPUT_BYTES)
            self.assertEqual(len(result["stderr"]), pspdev_probe.MAX_OUTPUT_BYTES)

    def test_timeout_is_reported_without_retry(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "tool"
            exe.write_bytes(b"x")
            calls = 0

            def runner(command, **kwargs):
                nonlocal calls
                calls += 1
                raise subprocess.TimeoutExpired(command, kwargs["timeout"])

            result = pspdev_probe.probe_executable(
                "tool", exe, (), runner=runner
            )
            self.assertEqual(result["status"], "timeout")
            self.assertEqual(calls, 1)

    def test_probe_tools_is_deterministic_and_marks_missing(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            existing = root / "psp-gcc"
            existing.write_bytes(b"x")

            def resolver(name, path=None):
                return str(existing) if name == "psp-gcc" else None

            def runner(command, **kwargs):
                return subprocess.CompletedProcess(
                    command, 0, stdout=b"v\n", stderr=b""
                )

            a = pspdev_probe.probe_tools(resolver=resolver, runner=runner)
            b = pspdev_probe.probe_tools(resolver=resolver, runner=runner)
            self.assertEqual(a, b)
            statuses = {item["name"]: item["status"] for item in a["tools"]}
            self.assertEqual(statuses["psp-gcc"], "ok")
            self.assertEqual(statuses["psp-ld"], "missing")
            self.assertEqual(
                [item["name"] for item in a["tools"]],
                sorted(pspdev_probe.TOOL_ARGS),
            )

    def test_real_runner_kills_output_flood_at_cap(self) -> None:
        result = pspdev_probe._run_bounded_process(
            [
                sys.executable,
                "-c",
                "import sys; sys.stdout.buffer.write(b'x' * 200000); "
                "sys.stdout.flush()",
            ],
            timeout=5.0,
            max_output=1024,
        )
        self.assertEqual(result["status"], "output_limit")
        self.assertTrue(result["stdout_truncated"])
        self.assertEqual(len(result["stdout"]), 1024)

    def test_real_runner_keeps_output_a_slow_reader_has_not_drained_yet(self) -> None:
        # The child writes and exits before its stdout reader is scheduled. The runner must
        # let the reader drain the pipe before closing it, or the tail is lost silently and the
        # result still says "completed" with nothing truncated.
        real_popen = subprocess.Popen

        class SlowReader:
            def __init__(self, process, stream):
                self._process = process
                self._stream = stream
                self._first = True

            def read(self, size):
                if self._first:
                    self._first = False
                    self._process.wait()
                    time.sleep(0.2)  # stands in for a reader thread the scheduler runs late
                return self._stream.read(size)

            def close(self):
                self._stream.close()

        def popen(*args, **kwargs):
            process = real_popen(*args, **kwargs)
            process.stdout = SlowReader(process, process.stdout)
            return process

        with mock.patch.object(pspdev_probe.subprocess, "Popen", popen):
            result = pspdev_probe._run_bounded_process(
                [sys.executable, "-c", "import sys; sys.stdout.write('identity-tail')"],
                timeout=10.0,
            )
        self.assertEqual(result["status"], "completed")
        self.assertEqual(result["returncode"], 0)
        self.assertEqual(result["stdout"], b"identity-tail")
        self.assertFalse(result["stdout_truncated"])

    def test_oversized_executable_fails_before_execution(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "tool"
            exe.write_bytes(b"0123456789")
            with self.assertRaises(pspdev_probe.ProbeError):
                pspdev_probe._sha256_file(exe, max_bytes=5)

    def test_static_size_over_the_cap_is_refused_before_any_read(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "tool"
            exe.write_bytes(b"0123456789")
            with mock.patch.object(pspdev_probe.Path, "open") as opened:
                with self.assertRaises(pspdev_probe.ProbeError):
                    pspdev_probe._sha256_file(exe, max_bytes=5)
            opened.assert_not_called()

    def test_size_cap_stops_the_read_when_the_file_grows_past_it(self) -> None:
        # The stat reports a size under the cap; the stream holds three cap-sized blocks.
        mib = 1024 * 1024
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "tool"
            exe.write_bytes(b"x")
            reader = _Reader(bytes(3 * mib))
            stat = SimpleNamespace(st_size=1024)
            with mock.patch.object(pspdev_probe.Path, "stat", return_value=stat), \
                    mock.patch.object(pspdev_probe.Path, "open", return_value=reader):
                with self.assertRaises(pspdev_probe.ProbeError):
                    pspdev_probe._sha256_file(exe, max_bytes=mib)
            self.assertLess(reader.tell(), 3 * mib)

    def test_hash_refuses_a_file_that_shrank_while_it_was_read(self) -> None:
        # The digest must describe the size that was stat'ed, not a mix of two states of the file.
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "tool"
            exe.write_bytes(b"01234")
            stat = SimpleNamespace(st_size=10)
            with mock.patch.object(pspdev_probe.Path, "stat", return_value=stat):
                with self.assertRaises(pspdev_probe.ProbeError):
                    pspdev_probe._sha256_file(exe)

    def test_include_paths_keeps_local_paths_in_the_output(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "psp-config"
            exe.write_bytes(b"x")

            def runner(command, **kwargs):
                return subprocess.CompletedProcess(
                    command, 0, stdout=(str(exe.parent) + "\n").encode(), stderr=b""
                )

            result = pspdev_probe.probe_executable(
                "psp-config", exe, ("--pspsdk-path",), include_paths=True, runner=runner
            )
            self.assertIn(str(exe.parent), result["stdout"])
            self.assertNotIn("<redacted-path>", result["stdout"])

    def test_each_result_records_its_command_and_identity_fields(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "psp-gcc"
            exe.write_bytes(b"x")

            def runner(command, **kwargs):
                return subprocess.CompletedProcess(command, 0, stdout=b"", stderr=b"")

            result = pspdev_probe.probe_executable(
                "psp-gcc", exe, ("--version",), runner=runner
            )
            self.assertEqual(
                sorted(result),
                sorted([
                    "name", "status", "resolved_name", "binary_sha256", "size",
                    "command_args", "returncode", "stdout", "stderr",
                    "stdout_truncated", "stderr_truncated",
                ]),
            )
            self.assertEqual(result["command_args"], ["--version"])
            self.assertEqual(result["size"], 1)

    def test_a_tool_that_vanishes_after_lookup_is_a_probe_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            gone = str(Path(td) / "psp-gcc")
            report = pspdev_probe.probe_tools(resolver=lambda name, path=None: gone)
            statuses = {item["name"]: item for item in report["tools"]}
            self.assertEqual(statuses["psp-gcc"]["status"], "probe_error")
            self.assertEqual(statuses["psp-gcc"]["error"], "FileNotFoundError")

    def test_a_runner_os_error_is_reported_as_exec_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "tool"
            exe.write_bytes(b"x")

            def runner(command, **kwargs):
                raise PermissionError("denied")

            result = pspdev_probe.probe_executable(
                "tool", exe, ("--version",), runner=runner
            )
            self.assertEqual(result["status"], "exec_error")
            self.assertEqual(result["error"], "PermissionError")

    def test_the_privacy_block_states_whether_absolute_paths_are_included(self) -> None:
        def nothing(name, path=None):
            return None

        default = pspdev_probe.probe_tools(resolver=nothing)
        explicit = pspdev_probe.probe_tools(resolver=nothing, include_paths=True)
        self.assertFalse(default["privacy"]["absolute_paths_included"])
        self.assertTrue(explicit["privacy"]["absolute_paths_included"])

    def _main(self, argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = pspdev_probe.main(argv)
        return code, out.getvalue(), err.getvalue()

    def test_an_invalid_lock_exits_1_before_any_tool_is_probed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            lock = root / "lock.json"
            lock.write_text('{"schema": 999}', encoding="utf-8")
            out = root / "probe.json"
            with mock.patch.object(pspdev_probe, "probe_tools") as probe:
                code, _, err = self._main(["--lock", str(lock), "--out", str(out)])
            self.assertEqual(code, 1)
            self.assertIn("invalid lock", err)
            probe.assert_not_called()
            self.assertFalse(out.exists())

    def test_require_all_fails_on_missing_tools_and_on_probe_errors(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out = str(Path(td) / "probe.json")
            # Every status the CLI counts as an error must fail on its own, so
            # dropping any one of them from the production set is caught.
            for status, expected in (
                ("missing", 1),
                ("timeout", 1),
                ("output_limit", 1),
                ("exec_error", 1),
                ("probe_error", 1),
                ("completed", 0),
            ):
                with self.subTest(status=status):
                    stub = {"tools": [{"name": "psp-gcc", "status": status}]}
                    with mock.patch.object(pspdev_probe, "probe_tools", return_value=stub):
                        code, _, _ = self._main(["--out", out, "--require-all"])
                    self.assertEqual(code, expected)
            stub = {"tools": [{"name": "psp-gcc", "status": "missing"}]}
            with mock.patch.object(pspdev_probe, "probe_tools", return_value=stub):
                code, _, _ = self._main(["--out", out])
            self.assertEqual(code, 0)

    def test_path_option_is_the_search_path_and_flags_reach_the_probe(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out = str(Path(td) / "probe.json")
            stub: dict[str, list] = {"tools": []}
            with mock.patch.dict(os.environ, {"PATH": "from-environment"}):
                with mock.patch.object(pspdev_probe, "probe_tools", return_value=stub) as probe:
                    self._main(["--out", out])
                    self.assertEqual(probe.call_args.kwargs["search_path"], "from-environment")
                    self.assertFalse(probe.call_args.kwargs["include_paths"])
                    self._main(["--out", out, "--path", "explicit-dir", "--include-paths"])
                    self.assertEqual(probe.call_args.kwargs["search_path"], "explicit-dir")
                    self.assertTrue(probe.call_args.kwargs["include_paths"])


if __name__ == "__main__":
    unittest.main()
