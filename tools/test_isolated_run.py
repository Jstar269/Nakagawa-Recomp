# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Contract tests for tools/isolated_run.py, on a synthetic Memory Stick tree and stub commands."""

from __future__ import annotations

import contextlib
import hashlib
import io
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import isolated_run  # noqa: E402

# Writes argv[2] under the directory named by the environment variable argv[1].
STUB = (
    "import os, sys, pathlib\n"
    "t = pathlib.Path(os.environ[sys.argv[1]]) / sys.argv[2]\n"
    "t.parent.mkdir(parents=True, exist_ok=True)\n"
    "t.write_text('x')\n"
)


class IsolatedRunTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        base = Path(tmp.name)
        self.ms = base / "ms"
        (self.ms / "PSP" / "SAVEDATA").mkdir(parents=True)
        (self.ms / "PSP" / "SAVEDATA" / "A.BIN").write_bytes(b"save")
        self.settings = base / "settings.ini"
        self.settings.write_text("a=1")
        self.work = base / "work"
        self.work.mkdir()

    def _main(self, *tail: str, settings: bool = False) -> tuple[int, str]:
        argv = ["--memstick", str(self.ms), "--work-dir", str(self.work)]
        if settings:
            argv += ["--settings", str(self.settings), "--settings-env", "SR_TEST_SETTINGS"]
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            code = isolated_run.main([*argv, "--", sys.executable, *tail])
        return code, out.getvalue()

    def test_write_to_copy_passes(self) -> None:
        code, out = self._main("-c", STUB, "SR_MEMSTICK", "PSP/SAVEDATA/NEW.BIN")
        self.assertEqual(code, 0, out)
        self.assertIn("ORIGINALS_UNCHANGED", out)
        self.assertFalse((self.ms / "PSP" / "SAVEDATA" / "NEW.BIN").exists())
        self.assertEqual(
            len(list(self.work.glob("isolated-*/memstick/PSP/SAVEDATA/NEW.BIN"))), 1)

    def test_settings_write_to_copy_passes(self) -> None:
        # The variable names the copied settings file, so write beside it, not under it.
        stub = ("import os, sys, pathlib\n"
                "pathlib.Path(os.environ[sys.argv[1]]).with_name(sys.argv[2]).write_text('x')\n")
        code, out = self._main("-c", stub, "SR_TEST_SETTINGS", "extra.ini", settings=True)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.settings.read_text(), "a=1")
        # The write must land beside the copy: an exported original path would put
        # extra.ini beside the original and leave settings.ini itself unchanged.
        self.assertFalse((self.settings.parent / "extra.ini").exists())
        self.assertEqual(len(list(self.work.glob("isolated-*/settings0/extra.ini"))), 1)

    def test_write_to_original_fails_and_names_file(self) -> None:
        stub = "import pathlib; pathlib.Path(%r).write_bytes(b'bad')" % str(
            self.ms / "PSP" / "SAVEDATA" / "A.BIN")
        code, out = self._main("-c", stub)
        self.assertEqual(code, isolated_run.ORIGINAL_CHANGED_STATUS)
        self.assertIn("ORIGINAL_CHANGED", out)
        self.assertIn("PSP/SAVEDATA/A.BIN", out)

    def test_created_file_in_original_is_named(self) -> None:
        stub = "import pathlib; pathlib.Path(%r).write_text('x')" % str(self.ms / "NEW.TXT")
        code, out = self._main("-c", stub)
        self.assertEqual(code, isolated_run.ORIGINAL_CHANGED_STATUS)
        self.assertIn("NEW.TXT", out)

    def test_changed_settings_original_fails(self) -> None:
        stub = "import pathlib; pathlib.Path(%r).write_text('b=2')" % str(self.settings)
        code, out = self._main("-c", stub, settings=True)
        self.assertEqual(code, isolated_run.ORIGINAL_CHANGED_STATUS)
        self.assertIn("settings0", out)

    def test_work_dir_inside_original_refused(self) -> None:
        self.work = self.ms / "work"
        self.work.mkdir()
        code, _ = self._main("-c", "pass")
        self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS)

    def test_command_status_passes_through(self) -> None:
        code, _ = self._main("-c", "raise SystemExit(7)")
        self.assertEqual(code, 7)

    def test_wrapper_codes_never_collide_with_a_commands_own_status(self) -> None:
        # A gate's 3 (no verdict) and argparse's 2 pass through and cannot be mistaken for
        # the wrapper's "original changed" or "setup failed".
        self.assertEqual(len({2, 3, isolated_run.SETUP_FAILED_STATUS,
                              isolated_run.ORIGINAL_CHANGED_STATUS}), 4)
        for own in (2, 3):
            with self.subTest(status=own):
                code, out = self._main("-c", f"raise SystemExit({own})")
                self.assertEqual(code, own)
                self.assertIn(f"ORIGINALS_UNCHANGED: command_status={own}", out)

    def test_a_copy_failure_is_a_setup_failure(self) -> None:
        def refuse(*_args, **_kwargs):
            raise OSError("synthetic copy failure")

        with mock.patch.object(isolated_run.shutil, "copytree", refuse):
            code, out = self._main("-c", "raise SystemExit(0)")
        self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS)
        self.assertIn("setup failed", out)
        self.assertIn("synthetic copy failure", out)
        self.assertNotIn("ORIGINALS_UNCHANGED", out)

    def test_a_command_that_cannot_start_still_rechecks_the_originals(self) -> None:
        argv = ["--memstick", str(self.ms), "--work-dir", str(self.work), "--",
                str(self.work / "no-such-command")]
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            code = isolated_run.main(argv)
        self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS, out.getvalue())
        self.assertIn("could not be started", out.getvalue())
        self.assertIn("ORIGINALS_UNCHANGED: command_status=not-started", out.getvalue())

    def test_snapshot_hashes_in_chunks_not_whole_files(self) -> None:
        # A multi-GiB ISO on the stick must never be read into memory in one piece.
        big = self.ms / "ISO" / "BIG.ISO"
        big.parent.mkdir()
        big.write_bytes(b"Z" * (3 * isolated_run._HASH_CHUNK + 7))

        def whole_file_read(_self, *_args, **_kwargs):
            raise AssertionError("snapshot read a whole file into memory")

        with mock.patch.object(Path, "read_bytes", whole_file_read):
            tree = isolated_run.snapshot(self.ms)
            single = isolated_run.snapshot(big)
        expected = hashlib.sha256(big.read_bytes()).hexdigest()
        self.assertEqual(tree["ISO/BIG.ISO"], expected)
        self.assertEqual(single, {".": expected})

    def _invoke(self, argv: list[str]) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            code = isolated_run.main(argv)
        return code, out.getvalue()

    def _argv(self, *extra: str) -> list[str]:
        return ["--memstick", str(self.ms), "--work-dir", str(self.work), *extra,
                "--", sys.executable, "-c", "raise SystemExit(0)"]

    def test_a_deleted_original_file_is_reported(self) -> None:
        """A soak that deletes a real save must fail, not report the originals unchanged."""
        stub = "import pathlib; pathlib.Path(%r).unlink()" % str(
            self.ms / "PSP" / "SAVEDATA" / "A.BIN")
        code, out = self._main("-c", stub)
        self.assertEqual(code, isolated_run.ORIGINAL_CHANGED_STATUS, out)
        self.assertIn("PSP/SAVEDATA/A.BIN", out)

    def test_the_first_differing_path_is_the_sorted_first(self) -> None:
        """The report names a stable, first-in-order path so two runs give the same line."""
        stub = ("import pathlib\n"
                "for n in (%r, %r):\n"
                "    pathlib.Path(n).write_text('x')\n") % (
                    str(self.ms / "ZZ.TXT"), str(self.ms / "AA.TXT"))
        code, out = self._main("-c", stub)
        self.assertEqual(code, isolated_run.ORIGINAL_CHANGED_STATUS, out)
        self.assertIn("first differing path: AA.TXT", out)

    def test_work_dir_equal_to_the_memstick_is_refused(self) -> None:
        """The copy folder may never be the original itself."""
        argv = ["--memstick", str(self.ms), "--work-dir", str(self.ms), "--",
                sys.executable, "-c", "raise SystemExit(0)"]
        code, out = self._invoke(argv)
        self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS, out)
        self.assertIn("work dir overlaps an original", out)

    def test_work_dir_containing_the_memstick_is_refused(self) -> None:
        """A work folder above the original would copy the stick into itself."""
        self.ms = self.work / "ms"
        self.ms.mkdir()
        code, out = self._invoke(self._argv())
        self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS, out)
        self.assertIn("work dir overlaps an original", out)

    def test_work_dir_overlapping_a_settings_original_is_refused(self) -> None:
        """Settings originals are protected from the copy folder like the stick."""
        inside = self.work / "settings.ini"
        inside.write_text("a=1")
        code, out = self._invoke(self._argv("--settings", str(inside),
                                            "--settings-env", "SR_TEST_SETTINGS"))
        self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS, out)
        self.assertIn(f"overlaps an original: {inside.resolve()}", out)
        self.assertEqual(list(self.work.glob("isolated-*")), [])

    def test_a_missing_memstick_is_named_and_nothing_is_copied(self) -> None:
        """A typo in --memstick must be reported as such, not as a copy error."""
        self.ms = self.ms / "absent"
        code, out = self._invoke(self._argv())
        self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS, out)
        self.assertIn("memstick is not a directory", out)
        self.assertEqual(list(self.work.glob("isolated-*")), [])

    def test_a_missing_work_dir_is_named(self) -> None:
        """A typo in --work-dir must say the folder has to exist."""
        self.work = self.work / "absent"
        code, out = self._invoke(self._argv())
        self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS, out)
        self.assertIn("work dir must exist", out)

    def test_settings_and_env_names_must_pair_up(self) -> None:
        """A settings file without its variable (or the reverse) is refused before any copy."""
        more_env = self._argv("--settings", str(self.settings), "--settings-env", "A",
                              "--settings-env", "B")
        fewer_env = self._argv("--settings", str(self.settings),
                               "--settings", str(self.settings.with_name("b.ini")),
                               "--settings-env", "A")
        for label, argv in (("extra env", more_env), ("missing env", fewer_env)):
            with self.subTest(label):
                code, out = self._invoke(argv)
                self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS, out)
                self.assertIn("one --settings-env per --settings", out)
                self.assertEqual(list(self.work.glob("isolated-*")), [])

    def test_no_command_is_a_setup_failure(self) -> None:
        """Nothing after -- is refused by the wrapper, with its own status and message."""
        code, out = self._invoke(["--memstick", str(self.ms), "--work-dir", str(self.work), "--"])
        self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS, out)
        self.assertIn("no command after --", out)

    def test_the_command_sees_a_copy_with_the_original_contents(self) -> None:
        """The soak must start from the real save data, or it tests the wrong state."""
        stub = ("import os, pathlib, sys\n"
                "ms = pathlib.Path(os.environ['SR_MEMSTICK'])\n"
                "ok = (ms / 'PSP' / 'SAVEDATA' / 'A.BIN').read_bytes() == b'save'\n"
                "st = pathlib.Path(os.environ['SR_TEST_SETTINGS'])\n"
                "ok = ok and st.read_text() == 'a=1'\n"
                "sys.exit(0 if ok else 5)\n")
        code, out = self._main("-c", stub, settings=True)
        self.assertEqual(code, 0, out)

    def test_the_settings_variable_keeps_the_original_file_name(self) -> None:
        """A program that looks at the settings file name still finds it on the copy."""
        stub = ("import os, pathlib, sys\n"
                "sys.exit(0 if pathlib.Path(os.environ['SR_TEST_SETTINGS']).name == "
                "'settings.ini' else 5)\n")
        code, out = self._main("-c", stub, settings=True)
        self.assertEqual(code, 0, out)

    def test_a_settings_folder_is_copied_whole(self) -> None:
        """A settings folder, not only a file, is copied, and its copy is what the command gets."""
        folder = self.work.parent / "cfg"
        (folder / "sub").mkdir(parents=True)
        (folder / "sub" / "x.ini").write_text("k=1")
        stub = ("import os, pathlib, sys\n"
                "p = pathlib.Path(os.environ['SR_TEST_SETTINGS']) / 'sub' / 'x.ini'\n"
                "sys.exit(0 if p.read_text() == 'k=1' else 5)\n")
        code, out = self._invoke(["--memstick", str(self.ms), "--work-dir", str(self.work),
                                  "--settings", str(folder), "--settings-env", "SR_TEST_SETTINGS",
                                  "--", sys.executable, "-c", stub])
        self.assertEqual(code, 0, out)

    def test_each_settings_original_is_checked_under_its_own_label(self) -> None:
        """With two settings files, a change to either is caught and the right one is named."""
        second = self.settings.with_name("second.ini")
        second.write_text("b=1")
        for victim, label in ((self.settings, "settings0"), (second, "settings1")):
            with self.subTest(label):
                stub = "import pathlib; pathlib.Path(%r).write_text('changed')" % str(victim)
                code, out = self._invoke([
                    "--memstick", str(self.ms), "--work-dir", str(self.work),
                    "--settings", str(self.settings), "--settings-env", "SR_A",
                    "--settings", str(second), "--settings-env", "SR_B",
                    "--", sys.executable, "-c", stub])
                self.assertEqual(code, isolated_run.ORIGINAL_CHANGED_STATUS, out)
                self.assertIn(f"ORIGINAL_CHANGED: {label} ", out)
                victim.write_text("a=1" if victim is self.settings else "b=1")

    def test_the_copy_folder_is_announced_and_exists(self) -> None:
        """The caller finds the kept copy from the printed line."""
        code, out = self._invoke(self._argv())
        self.assertEqual(code, 0, out)
        lines = [ln for ln in out.splitlines() if ln.startswith("ISOLATED_RUN: copy=")]
        self.assertEqual(len(lines), 1, out)
        copy = Path(lines[0].split("copy=", 1)[1])
        self.assertTrue((copy / "memstick" / "PSP" / "SAVEDATA" / "A.BIN").is_file())

    def test_a_partial_copy_is_named_after_a_failed_setup(self) -> None:
        """After a failed copy the person is told where the partial copy was left."""
        def refuse(*_args, **_kwargs):
            raise OSError("synthetic copy failure")

        with mock.patch.object(isolated_run.shutil, "copytree", refuse):
            code, out = self._invoke(self._argv())
        self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS, out)
        left = list(self.work.glob("isolated-*"))
        self.assertEqual(len(left), 1)
        # isolated_run resolves the work folder, so compare the long spelling: a Windows TEMP may be 8.3 short.
        self.assertIn(f"(partial copy={left[0].resolve()})", out)

    def test_any_start_failure_still_rechecks_and_is_reported(self) -> None:
        """A command that exists but cannot run (permission) is a start failure, not a crash."""
        def denied(*_args, **_kwargs):
            raise PermissionError("synthetic denied")

        with mock.patch.object(isolated_run.subprocess, "run", denied):
            code, out = self._invoke(self._argv())
        self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS, out)
        self.assertIn("could not be started", out)
        self.assertIn("command_status=not-started", out)

    def test_a_failed_second_hash_of_an_original_is_a_setup_failure(self) -> None:
        """If the originals cannot be read again, the run must not claim they are unchanged."""
        real = isolated_run.snapshot
        calls: list[Path] = []

        def flaky(root: Path) -> dict[str, str]:
            calls.append(root)
            if len(calls) > 1:
                raise OSError("synthetic unreadable")
            result: dict[str, str] = real(root)
            return result

        with mock.patch.object(isolated_run, "snapshot", flaky):
            code, out = self._invoke(self._argv())
        self.assertEqual(code, isolated_run.SETUP_FAILED_STATUS, out)
        self.assertIn("cannot hash memstick", out)
        self.assertNotIn("ORIGINALS_UNCHANGED", out)

    def test_the_command_inherits_the_callers_environment(self) -> None:
        """Only the copy variables are added; the rest of the environment passes through."""
        stub = "import os, sys; sys.exit(0 if os.environ.get('SR_INHERIT') == 'yes' else 5)"
        with mock.patch.dict(isolated_run.os.environ, {"SR_INHERIT": "yes"}):
            code, out = self._main("-c", stub)
        self.assertEqual(code, 0, out)


if __name__ == "__main__":
    unittest.main()
