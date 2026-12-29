# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""NK_HEADLESS_SDL3=1 (mk/selftests.mk): its refusals, its absence, and the stand-in's selftest.

The switch builds the headless native selftests on a POSIX host without SDL3 against the
test-only stand-in in tests/native/sdl3_headless.{h,c}. Hosted Linux has SDL3, so no hosted
native job builds the stand-in; this module is what does:

* each refusal (SDL3 found by discovery, NK_REQUIRE_SDL3=1, a non-POSIX target, a clean goal
  that skips discovery) stops Make by name, and a clean goal on its own still runs;
* without the switch the make database names it only in the public target catalog, and its
  two targets stop by name rather than build nothing;
* the stand-in's own contract check (`sdl3-headless-selftest`) builds and passes with gcc.
  ``SDL3_PROVIDER=none`` on the command line stands for a host without SDL3, so the target
  builds the same way on a host that has one. The scheduler also runs with the stand-in,
  whose forwarding headers come before any installed SDL3 on the include path, and the
  selftest's first check fails if a real SDL3 header was read instead.

On Windows, the off-POSIX refusal is checked instead.
"""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
# The platform is its own skip below, so a compiler lookup answers only whether the compiler is there.
POSIX_MAKE = shutil.which("make")
POSIX_CC = shutil.which("gcc") or shutil.which("cc")
WINDOWS_MAKE = shutil.which("mingw32-make")
WINDOWS_CC = shutil.which("gcc")
# Each class stacks its skips outermost first: the platform, then make, then the compiler, so a
# TOOLCHAIN_MISSING: skip fires only for a host of the right platform that lacks the compiler.
POSIX_ONLY = "NK_HEADLESS_SDL3 builds on a POSIX host"
POSIX_NO_MAKE = "NK_HEADLESS_SDL3 builds with make; none found here"
# Off Windows the Windows case is WINDOWS_ONLY, never TOOLCHAIN_MISSING: hosted python_tools fails on that.
WINDOWS_ONLY = "WINDOWS_ONLY: the off-POSIX refusal is checked on a Windows host"
WINDOWS_NO_MAKE = "the off-POSIX refusal is checked with mingw32-make; none found here"
# A host with SDL3 discovered, without asking pkg-config: the command line overrides discovery.
SDL3_FOUND = ("SDL3_PROVIDER=pkg_config", "SDL3_VERSION=3.4.22", "SDL3_ERROR=")
SDL3_ABSENT = ("SDL3_PROVIDER=none", "SDL3_VERSION=none", "SDL3_ERROR=")
_SWITCH_VARIABLES = ("NK_HEADLESS_SDL3", "NK_REQUIRE_SDL3", "NK_TARGET", "MAKEFLAGS", "MAKELEVEL", "MFLAGS")


def _make(make: str, cc: str, build_root: str, *args: str, timeout: int = 300) -> subprocess.CompletedProcess[str]:
    """Run make at the repository root with the switch's own variables taken only from *args*."""
    env = {key: value for key, value in os.environ.items() if key not in _SWITCH_VARIABLES}
    command = [make, "-C", str(ROOT), f"CC={cc}", "GAME_NAME=ci", f"BUILD_ROOT={build_root}", *args]
    return subprocess.run(command, cwd=ROOT, env=env, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=timeout, check=False)


@unittest.skipUnless(os.name == "posix", POSIX_ONLY)
@unittest.skipUnless(POSIX_MAKE, POSIX_NO_MAKE)
@unittest.skipUnless(POSIX_CC, "TOOLCHAIN_MISSING: NK_HEADLESS_SDL3 builds with gcc or cc; none found here")
class PosixHeadlessSwitchTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="nk-headless-switch-")
        self.addCleanup(self._tmp.cleanup)
        self.build_root = Path(self._tmp.name).as_posix()

    def make(self, *args: str, timeout: int = 300) -> subprocess.CompletedProcess[str]:
        assert POSIX_MAKE and POSIX_CC
        return _make(POSIX_MAKE, POSIX_CC, self.build_root, *args, timeout=timeout)

    def assert_refused(self, result: subprocess.CompletedProcess[str], reason: str) -> None:
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(reason, result.stderr, result.stdout + result.stderr)
        # Refused while Make reads its files: nothing was built or planned.
        self.assertNotIn("sdl3_headless.c", result.stdout)

    def test_refused_where_discovery_found_sdl3(self) -> None:
        result = self.make("NK_HEADLESS_SDL3=1", *SDL3_FOUND, "-n", "hle-thread-selftest")
        self.assert_refused(result, "NK_HEADLESS_SDL3=1 is refused: build discovery found SDL3 (pkg_config 3.4.22)")

    def test_refused_under_require_sdl3(self) -> None:
        result = self.make("NK_HEADLESS_SDL3=1", "NK_REQUIRE_SDL3=1", *SDL3_ABSENT, "-n", "hle-thread-selftest")
        self.assert_refused(result, "NK_HEADLESS_SDL3=1 and NK_REQUIRE_SDL3=1 contradict each other")

    def test_refused_for_a_non_posix_target(self) -> None:
        result = self.make("NK_HEADLESS_SDL3=1", "NK_TARGET=android", "-n", "hle-thread-selftest")
        self.assert_refused(result, "NK_HEADLESS_SDL3=1 is for a POSIX host without SDL3 (this build targets android)")

    def test_refused_beside_a_clean_goal(self) -> None:
        # A clean goal skips build discovery, so SDL3 would read as absent even where it is installed.
        result = self.make("NK_HEADLESS_SDL3=1", "-n", "clean", "hle-thread-selftest")
        self.assert_refused(result, "NK_HEADLESS_SDL3=1 is refused beside a clean goal")

    def test_a_clean_goal_on_its_own_still_runs(self) -> None:
        result = self.make("NK_HEADLESS_SDL3=1", "-n", "clean")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_without_the_switch_the_make_database_names_only_its_catalog_entries(self) -> None:
        # The public target catalog lists the two stand-in targets, and each is a rule that stops
        # Make (below); nothing else in the database names the switch or the stand-in.
        allowed = ("PUBLIC_TARGETS :=", ".PHONY:", "HELP_DESCRIPTION_sdl3-headless-shim :=",
                   "HELP_DESCRIPTION_sdl3-headless-selftest :=", "sdl3-headless-shim:",
                   "sdl3-headless-selftest:", "\t$(error $@ needs NK_HEADLESS_SDL3=1")
        for discovery in (SDL3_FOUND, SDL3_ABSENT):
            with self.subTest(discovery=discovery[0]):
                result = self.make(*discovery, "-p", "-n", "heap-selftest")
                self.assertEqual(result.returncode, 0, result.stderr)
                database = result.stdout
                self.assertIn("NK_TARGET_OS", database)  # the database was printed
                # Its variables and its targets; a file list may still name the sources.
                naming = [line for line in database.splitlines()
                          if "NK_HEADLESS_SDL3" in line or "sdl3-headless" in line]
                self.assertTrue(naming, "the catalog lists the stand-in's targets")
                self.assertEqual([line for line in naming if not line.startswith(allowed)], [])

    def test_without_the_switch_the_stand_in_targets_stop_by_name(self) -> None:
        # Listed in `make help`, they must not report success having built nothing.
        for discovery in (SDL3_FOUND, SDL3_ABSENT):
            for target in ("sdl3-headless-shim", "sdl3-headless-selftest"):
                with self.subTest(discovery=discovery[0], target=target):
                    result = self.make(*discovery, "-n", target)
                    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn(f"{target} needs NK_HEADLESS_SDL3=1", result.stderr)
                    self.assertNotIn("sdl3_headless.c", result.stdout)

    def test_core_only_selftests_link_neither_sdl3_nor_vulkan(self) -> None:
        # #3603: these selftests use no SDL3 and no Vulkan, so a host without either builds them
        # without the switch; where discovery found SDL3, their link lines still leave it out.
        binaries = {"heap-selftest": "heap_selftest.exe", "profiler-selftest": "profiler_selftest.exe",
                    "vfpu-tables-selftest": "vfpu_tables_selftest.exe",
                    "vfpu-interp-selftest": "vfpu_interp_selftest.exe",
                    "watchpoints-file-selftest": "watchpoints_file_selftest.exe",
                    "dispatch-isolation-selftest-one": "dispatch_isolation_selftest_generic.exe"}
        for discovery in (SDL3_FOUND, SDL3_ABSENT):
            for target, binary in binaries.items():
                with self.subTest(discovery=discovery[0], target=target):
                    result = self.make(*discovery, "-n", target)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    links = [line for line in result.stdout.replace("\\\n", " ").splitlines()
                             if "-o " in line and f"/{binary}" in line]
                    self.assertEqual(len(links), 1, result.stdout)
                    self.assertNotIn("-lSDL3", links[0])
                    self.assertNotIn("-lvulkan", links[0])

    def test_scheduler_with_the_stand_in(self) -> None:
        result = self.make("NK_HEADLESS_SDL3=1", *SDL3_ABSENT, "sched-selftest-one", timeout=600)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertRegex(result.stdout + result.stderr, r"sched_selftest: [1-9][0-9]* checks, 0 failures")

    def test_the_stand_in_selftest_builds_and_passes(self) -> None:
        result = self.make("NK_HEADLESS_SDL3=1", *SDL3_ABSENT, "sdl3-headless-selftest", timeout=600)
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertNotIn("FAIL:", output)
        self.assertRegex(result.stdout, r"sdl3_headless_selftest: [1-9][0-9]* checks, 0 failures")
        # Its forwarding headers name the stand-in, so <SDL3/...> reaches it before any installed SDL3.
        forward = Path(self.build_root, "sdl3-headless", "include", "SDL3", "SDL.h").read_text(encoding="utf-8")
        self.assertIn((ROOT / "tests" / "native" / "sdl3_headless.h").as_posix(), forward)


@unittest.skipUnless(os.name == "nt", WINDOWS_ONLY)
@unittest.skipUnless(WINDOWS_MAKE, WINDOWS_NO_MAKE)
@unittest.skipUnless(WINDOWS_CC, "TOOLCHAIN_MISSING: the off-POSIX refusal is checked with gcc; none found here")
class WindowsHeadlessSwitchTests(unittest.TestCase):
    def test_refused_off_posix(self) -> None:
        assert WINDOWS_MAKE and WINDOWS_CC
        with tempfile.TemporaryDirectory(prefix="nk-headless-switch-") as build_root:
            result = _make(WINDOWS_MAKE, WINDOWS_CC, Path(build_root).as_posix(),
                           "NK_HEADLESS_SDL3=1", "-n", "hle-thread-selftest")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("NK_HEADLESS_SDL3=1 is for a POSIX host without SDL3 (this build targets windows)",
                      result.stderr)


if __name__ == "__main__":
    unittest.main()
