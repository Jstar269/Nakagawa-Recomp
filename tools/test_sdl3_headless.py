# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The NK_HEADLESS_SDL3=1 switch (mk/selftests.mk) and its test-only SDL3 stand-in.

The switch is refused wherever build discovery finds SDL3, so no hosted job that installs SDL3
ever builds the stand-in. These tests keep the guard and the stand-in honest there too: each
refusal is checked with ``make -n`` and command-line overrides of the discovery result, and on
a POSIX host the stand-in's own selftest is built and run with discovery overridden to report
no SDL3 (it touches no production target).
"""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
MAKE = shutil.which("make")
GCC = shutil.which("gcc")
POSIX_HOST = os.name == "posix" and not sys.platform.startswith(("cygwin", "msys"))

#: Discovery's result as a host without SDL3 reports it.
NO_SDL3 = ("SDL3_PROVIDER=none", "SDL3_VERSION=none", "SDL3_ERROR=")
#: Discovery's result as a host with SDL3 reports it.
WITH_SDL3 = ("SDL3_PROVIDER=pkg_config", "SDL3_VERSION=3.4.22", "SDL3_ERROR=")


def _environment() -> dict[str, str]:
    env = dict(os.environ)
    for name in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "NK_HEADLESS_SDL3", "NK_REQUIRE_SDL3"):
        env.pop(name, None)
    return env


@unittest.skipUnless(POSIX_HOST, "the switch is for a POSIX host; Windows builds refuse it by design")
@unittest.skipUnless(MAKE, "GNU Make is required")
class HeadlessSwitchTests(unittest.TestCase):
    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="nk-sdl3-headless-")
        self.addCleanup(scratch.cleanup)
        self.build_root = Path(scratch.name)

    def _make(self, *arguments: str, dry_run: bool = True) -> subprocess.CompletedProcess[str]:
        command = [
            str(MAKE), *(("-n",) if dry_run else ()), "CC=gcc", "GAME_NAME=ci",
            f"BUILD_ROOT={self.build_root.as_posix()}", *arguments,
        ]
        return subprocess.run(command, cwd=ROOT, env=_environment(), capture_output=True,
                              text=True, timeout=900, check=False)

    def _assert_refused(self, proc: subprocess.CompletedProcess[str], message: str) -> None:
        self.assertNotEqual(proc.returncode, 0, proc.stdout)
        self.assertIn(message, proc.stderr)
        self.assertNotIn("libsdl3_headless.a", proc.stdout)

    def test_a_host_with_sdl3_refuses_the_switch(self) -> None:
        proc = self._make("NK_HEADLESS_SDL3=1", *WITH_SDL3, "heap-selftest")
        self._assert_refused(proc, "build discovery found SDL3 (pkg_config 3.4.22)")

    def test_the_switch_and_nk_require_sdl3_contradict(self) -> None:
        proc = self._make("NK_HEADLESS_SDL3=1", "NK_REQUIRE_SDL3=1", *NO_SDL3, "heap-selftest")
        self._assert_refused(proc, "NK_HEADLESS_SDL3=1 and NK_REQUIRE_SDL3=1 contradict each other")

    def test_a_clean_goal_beside_the_switch_is_refused(self) -> None:
        # A clean goal skips SDL3 discovery, so discovery cannot vouch that SDL3 is absent.
        for goal in ("clean", "distclean"):
            with self.subTest(goal=goal):
                proc = self._make("NK_HEADLESS_SDL3=1", goal, "heap-selftest")
                self._assert_refused(proc, f"cannot share a command line with {goal}")

    def test_a_target_other_than_posix_refuses_the_switch(self) -> None:
        proc = self._make("NK_HEADLESS_SDL3=1", "NK_TARGET=android", "heap-selftest")
        self._assert_refused(proc, "is for a POSIX host without SDL3 (this build targets android)")

    def test_a_host_without_sdl3_links_the_stand_in_only_into_the_listed_targets(self) -> None:
        headless = self._make("-B", "NK_HEADLESS_SDL3=1", *NO_SDL3, "heap-selftest")
        self.assertEqual(headless.returncode, 0, headless.stderr)
        self.assertIn("libsdl3_headless.a", headless.stdout)
        self.assertIn("sdl3_headless_selftest.exe", headless.stdout)
        self.assertNotIn("-lSDL3", headless.stdout)
        # psmf-media-selftest links the presenter and is not in the list.
        presenter = self._make("-B", "NK_HEADLESS_SDL3=1", *NO_SDL3, "psmf-media-selftest")
        self.assertNotIn("libsdl3_headless.a", presenter.stdout)

    def test_without_the_switch_nothing_names_the_stand_in(self) -> None:
        for discovery in (NO_SDL3, WITH_SDL3):
            with self.subTest(discovery=discovery[0]):
                proc = self._make("-p", "-B", *discovery, "heap-selftest")
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertNotIn("sdl3_headless", proc.stdout)
                self.assertNotIn("NK_HEADLESS_SDL3", proc.stdout)


@unittest.skipUnless(POSIX_HOST, "the stand-in refuses a Windows compiler by design")
@unittest.skipUnless(MAKE, "GNU Make is required")
class StandInSelftestTests(unittest.TestCase):
    def test_the_stand_in_keeps_the_sdl3_contracts_its_selftest_checks(self) -> None:
        if not GCC:
            self.skipTest("TOOLCHAIN_MISSING: gcc is required")
        with tempfile.TemporaryDirectory(prefix="nk-sdl3-headless-") as scratch:
            proc = subprocess.run(
                [str(MAKE), "CC=gcc", "GAME_NAME=ci", f"BUILD_ROOT={Path(scratch).as_posix()}",
                 "NK_HEADLESS_SDL3=1", *NO_SDL3, "sdl3-headless-selftest"],
                cwd=ROOT, env=_environment(), capture_output=True, text=True, timeout=900,
                check=False,
            )
        self.assertEqual(proc.returncode, 0, proc.stdout[-4000:] + proc.stderr[-4000:])
        self.assertRegex(proc.stdout, r"sdl3_headless_selftest: \d+ checks, 0 failures")


if __name__ == "__main__":
    unittest.main()
