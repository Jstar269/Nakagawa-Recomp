# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""A release carries the build tools a game build uses, once each (#5987).

The rules in nk_core/prereq_fetcher.py are held against the build itself here: the commands Make
prints for a Windows title. A program the bundle lacks would stop every game build on a player's PC.
"""

from __future__ import annotations

import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

from nk_core.prereq_fetcher import BUNDLE_REQUIRED_FILES  # noqa: E402


class TestWindowsTitleBuild(unittest.TestCase):
    """What Make runs for a title on Windows, printed on any host."""

    commands: list[list[str]]

    @classmethod
    def setUpClass(cls) -> None:
        make = shutil.which("mingw32-make") or shutil.which("make")
        if make is None:
            raise unittest.SkipTest("TOOLCHAIN_MISSING: no Make on PATH")
        environment = {name: value for name, value in os.environ.items()
                       if name not in {"MAKEFLAGS", "MFLAGS", "MAKELEVEL", "MAKEOVERRIDES"}}
        with tempfile.TemporaryDirectory(prefix="nk-bundle-inputs-") as temporary:
            build = Path(temporary).as_posix()
            result = subprocess.run(
                [make, "-n", "--no-print-directory", "OS=Windows_NT", "CC=gcc", "PYTHON=python", "GAME_NAME=ci",
                 f"BUILD_ROOT={build}", f"BUILD_DIR={build}/ci", f"SDL3_DIR={build}/tools",
                 f"VULKAN_SDK={build}/tools", "compile"],
                cwd=ROOT, env=environment, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if result.returncode:
            raise AssertionError(result.stderr[-2000:])
        lines = result.stdout.replace("\\\n", " ").splitlines()
        cls.commands = [shlex.split(line) for line in lines if line and not re.match(r"\w+ profile: ", line)]

    def test_every_program_the_build_runs_is_bundled(self) -> None:
        bundled = {Path(path).stem for path in BUNDLE_REQUIRED_FILES
                   if path.startswith(("python/", "msys64/ucrt64/bin/"))}
        used = {command[0].removesuffix(".exe") for command in self.commands}
        self.assertLessEqual({"gcc", "python", "windres"}, used)
        self.assertEqual(used - bundled, {"powershell"}, "Windows has PowerShell; the rest must be in the bundle")


if __name__ == "__main__":
    unittest.main()
