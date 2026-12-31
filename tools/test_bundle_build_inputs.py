# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""A release carries the build tools a game build uses, once each, and nothing else (#5987, #5997).

The rules in nk_core/prereq_fetcher.py are held against the build itself here: the commands Make prints
for a Windows title, the programs nk_cli.py compiles for itself, and on Windows what GCC links and
includes. A program, library or header the bundle lacks would stop every game build on a player's PC.
"""

from __future__ import annotations

import ast
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

from nk_core import prereq_fetcher  # noqa: E402
from nk_core.prereq_fetcher import BUNDLE_LIBRARIES, BUNDLE_REQUIRED_FILES  # noqa: E402

#: What GCC adds to a link by itself. TestWindowsCompiler asks the real one.
GCC_LIBRARIES = {"mingw32", "mingwex", "msvcrt", "kernel32", "pthread", "advapi32", "shell32", "user32"}
GCC_OBJECTS = {"crt2.o", "crtbegin.o", "default-manifest.o", "crtend.o"}


def make_title(build: Path, toolchain: str, *goals: str) -> str:
    """Make's output for a title's Windows build in ``build``, with this SDL3 and Vulkan prefix, on any host."""
    make = shutil.which("mingw32-make") or shutil.which("make")
    if make is None:
        raise unittest.SkipTest("TOOLCHAIN_MISSING: no Make on PATH")
    environment = {name: value for name, value in os.environ.items()
                   if name not in {"MAKEFLAGS", "MFLAGS", "MAKELEVEL", "MAKEOVERRIDES"}}
    result = subprocess.run(
        [make, "--no-print-directory", "OS=Windows_NT", "CC=gcc", f"PYTHON={Path(sys.executable).as_posix()}",
         "POWERSHELL=powershell.exe", "GAME_NAME=ci", f"BUILD_ROOT={build.as_posix()}",
         f"BUILD_DIR={build.as_posix()}/ci", f"SDL3_DIR={toolchain}", f"VULKAN_SDK={toolchain}", *goals],
        cwd=ROOT, env=environment, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if result.returncode:
        raise AssertionError(result.stderr[-2000:])
    return result.stdout


def title_build_commands(build: Path, toolchain: str) -> list[list[str]]:
    lines = make_title(build, toolchain, "-n", "compile").replace("\\\n", " ").splitlines()
    return [shlex.split(line) for line in lines if line and not re.match(r"\w+ profile: ", line)]


def linked(words: list[str]) -> set[str]:
    return {match[1] for word in words if (match := re.fullmatch(r"-l([\w+-]+)", word))}


class TestTitleBuild(unittest.TestCase):
    """What a title's build runs and links, on any host."""

    commands: list[list[str]]

    @classmethod
    def setUpClass(cls) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-bundle-inputs-") as temporary:
            cls.commands = title_build_commands(Path(temporary), "no-such-toolchain")

    def test_stale_sdk_stops_the_runtime_before_compilation(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-bundle-inputs-") as temporary:
            build = Path(temporary)
            stale = (build / "old SDK").as_posix()
            for obj in ("sdl3vk.o", "gui.o", "nk_ui_vk.o"):
                with self.subTest(obj=obj):
                    with self.assertRaises(AssertionError) as caught:
                        make_title(build, stale, f"{build.as_posix()}/ci/{obj}")
                    self.assertIn(stale, str(caught.exception))
                    self.assertIn("does not exist", str(caught.exception))
                    self.assertIn("VULKAN_SDK", str(caught.exception))
                    self.assertIn("Clear", str(caught.exception))

    def test_only_missing_ucrt64_headers_skip_the_header_check(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-bundle-inputs-") as temporary:
            prefix = Path(temporary) / "msys64/ucrt64"
            case = TestWindowsCompiler()
            case.prefix = prefix
            with self.assertRaisesRegex(unittest.SkipTest, "TOOLCHAIN_MISSING: .*mingw-w64-ucrt-x86_64-vulkan-headers"):
                case.test_every_header_a_title_build_reads_is_carried()
            header = prefix / "include/vulkan/vulkan.h"
            header.parent.mkdir(parents=True)
            header.touch()
            with mock.patch(__name__ + ".make_title", side_effect=RuntimeError("started compilation")):
                with self.assertRaisesRegex(RuntimeError, "started compilation"):
                    case.test_every_header_a_title_build_reads_is_carried()

    def test_every_program_the_build_runs_is_bundled(self) -> None:
        bundled = {Path(path).stem for path in BUNDLE_REQUIRED_FILES
                   if path.startswith(("python/", "msys64/ucrt64/bin/")) and path.endswith(".exe")}
        used = {Path(command[0]).name.removesuffix(".exe") for command in self.commands
                if command[0] != Path(sys.executable).as_posix()}  # PYTHON, which is bundled too
        self.assertLessEqual({"gcc", "windres"}, used)
        # Make delegates DLL discovery to PowerShell.
        self.assertIn("Get-Command objdump", (TOOLS.parent / "tools/copy_build_assets.ps1").read_text(encoding="utf-8"))
        self.assertIn("objdump", bundled)
        headers = {path.split("/include/")[1] for path in BUNDLE_REQUIRED_FILES if "/include/" in path}
        self.assertLessEqual({"vulkan/vulkan.h", "vulkan/vk_platform.h", "vulkan/vulkan_core.h",
                              "SDL3/SDL.h", "SDL3/SDL_version.h", "SDL3_ttf/SDL_textengine.h"}, headers)
        self.assertEqual(used - bundled, {"powershell"}, "Windows has PowerShell; the rest must be in the bundle")

    def test_every_program_a_python_step_runs_is_bundled(self) -> None:
        # Make's output names only Python for such a step, so what it runs is read from its script (#6168).
        scripts = {command[1] for command in self.commands
                   if command[0] == Path(sys.executable).as_posix() and command[1].endswith(".py")}
        self.assertIn("tools/make_app_icon.py", scripts)
        used = set()
        for script in scripts:
            for node in ast.walk(ast.parse((ROOT / script).read_text(encoding="utf-8"))):
                if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                        and node.func.attr in {"run", "check_call", "check_output", "Popen"}
                        and node.args and isinstance(node.args[0], ast.List) and node.args[0].elts):
                    program = node.args[0].elts[0]
                    if isinstance(program, ast.Constant) and isinstance(program.value, str):
                        used.add(program.value)
        if "dlltool" in used:
            used.add("as")  # dlltool runs it from its own folder or PATH, where GCC's copy isn't
        on_path = {Path(path).stem for path in BUNDLE_REQUIRED_FILES if path.startswith("msys64/ucrt64/bin/")}
        self.assertEqual(used - on_path, set())

    def test_no_step_needs_the_link_time_optimiser(self) -> None:
        self.assertEqual([command for command in self.commands if any(word.startswith("-flto") for word in command)], [])

    def test_the_bundle_has_exactly_the_libraries_the_builds_link(self) -> None:
        links = [command for command in self.commands if command[0] == "gcc" and "-c" not in command]
        self.assertEqual(len(links), 1)
        title = linked(links[0])
        self.assertIn("vulkan-1", title)
        # The disc and decryption helpers and the vram decoder, which nk_cli.py compiles when it needs them.
        helpers = linked([node.value for module in (TOOLS / "nk_cli.py", *(TOOLS / "nk_core").glob("*.py"))
                          for node in ast.walk(ast.parse(module.read_text(encoding="utf-8")))
                          if isinstance(node, ast.Constant) and isinstance(node.value, str)])
        self.assertLessEqual({"winhttp", "m"}, helpers)
        names = [re.fullmatch(r"lib(.+?)(?:\.dll)?\.a", name) for name in BUNDLE_LIBRARIES]
        bundled = [match[1] for match in names if match]
        self.assertEqual(len(bundled), len(BUNDLE_LIBRARIES))
        # A title links SDL3's library, or one made from it that loads SDL3 late and needs delayimp (#6168).
        # SDL3_ttf is loaded at run time; the test below names who asks for its library.
        self.assertEqual(sorted(bundled),
                         sorted(title | helpers | GCC_LIBRARIES | {"SDL3", "SDL3_ttf", "delayimp"}))

    def test_the_bundle_has_the_headers_the_generators_write_into_a_games_c(self) -> None:
        # The bundle's headers are the ones the C sources include, but a game's own C comes from Python.
        written = {name.lower() for path in (ROOT / "tools").rglob("*.py") if not path.name.startswith("test_")
                   for name in re.findall(r"#[ ]*include[ ]*<([\w./+-]+)>", path.read_text(encoding="utf-8"))}
        self.assertLessEqual({"stdint.h", "math.h", "string.h"}, written)
        self.assertEqual(written - prereq_fetcher._source_includes(), set())

    def test_the_files_that_turn_in_game_text_on_are_required(self) -> None:
        # mk/build_common.mk builds a game without text, and without a word, when one of them is missing.
        probe, = re.findall(r"SDL3_TTF_AVAILABLE := (.*root=Path.*)", (ROOT / "mk/build_common.mk").read_text(encoding="utf-8"))
        files = re.findall(r"root/'([^']+)'", probe)
        self.assertEqual(len(files), 3)
        self.assertLessEqual({f"msys64/ucrt64/{name}" for name in files}, set(BUNDLE_REQUIRED_FILES))


def ucrt64_prefix() -> Path | None:
    """The UCRT64 folder of the GCC on PATH, when it is laid out as in a bundle or in MSYS2."""
    gcc = shutil.which("gcc") if os.name == "nt" else None
    prefix = Path(gcc).resolve().parents[1] if gcc else None
    return prefix if prefix and (prefix.parent.name, prefix.name) == ("msys64", "ucrt64") else None


@unittest.skipUnless(os.name == "nt", "WINDOWS_ONLY: asks the UCRT64 GCC on PATH")
class TestWindowsCompiler(unittest.TestCase):
    """What the real GCC links and includes, against the lists and the header rule."""

    prefix: Path

    @classmethod
    def setUpClass(cls) -> None:
        prefix = ucrt64_prefix()
        if prefix is None:
            raise unittest.SkipTest("TOOLCHAIN_MISSING: the GCC on PATH is no UCRT64 one")
        cls.prefix = prefix

    def test_gcc_adds_only_bundled_files_to_a_link(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            (Path(temporary) / "x.o").write_bytes(b"")
            result = subprocess.run(["gcc", "-###", "x.o", "-o", "x.exe"], cwd=temporary, capture_output=True, text=True)
        line, = (line for line in result.stderr.splitlines() if "collect2" in line)
        words = [word.replace("\\\\", "/") for word in shlex.split(line)]
        self.assertEqual(linked(words), GCC_LIBRARIES | {"gcc", "gcc_eh"})
        self.assertEqual({Path(word).name for word in words if word.endswith(".o")} - {"x.o"}, GCC_OBJECTS)
        required = {Path(path).name for path in BUNDLE_REQUIRED_FILES}
        self.assertLessEqual({*GCC_OBJECTS, "libgcc.a", "libgcc_eh.a"}, required)

    def test_every_header_a_title_build_reads_is_carried(self) -> None:
        if not (self.prefix / "include/vulkan/vulkan.h").is_file():
            raise unittest.SkipTest("TOOLCHAIN_MISSING: install mingw-w64-ucrt-x86_64-vulkan-headers")
        root = self.prefix.parents[1]
        headers = [path.relative_to(root).as_posix() for folder in ("include", "lib/gcc/x86_64-w64-mingw32")
                   for path in (self.prefix / folder).rglob("*") if path.is_file()]
        kept = {name.lower() for name in prereq_fetcher._build_headers(root, headers)}
        read: set[str] = set()
        with tempfile.TemporaryDirectory(prefix="nk-bundle-inputs-") as temporary:
            make_title(Path(temporary), self.prefix.as_posix(), "compile-inputs")  # the generated headers
            sources: dict[tuple[str, ...], list[str]] = {}
            for command in title_build_commands(Path(temporary), self.prefix.as_posix()):
                if command[0] == "gcc" and "-c" in command:
                    source = command[command.index("-c") + 1]
                    flags = tuple(word for word in command[1:] if re.match(r"-[DIOfW]|-std|-m", word))
                    if (ROOT / source).is_file():  # not the title's own code, which includes no more than these
                        sources.setdefault(flags, []).append(source)
            self.assertGreater(sum(map(len, sources.values())), 100)
            for flags, files in sources.items():
                result = subprocess.run(["gcc", "-M", *flags, *files], cwd=ROOT, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr[-2000:])
                for name in re.split(r"(?<!\\)\s+", result.stdout.replace("\\\n", " ")):
                    path = Path(os.path.normpath(name.replace("\\ ", " ")))
                    if path.is_relative_to(self.prefix):
                        read.add(path.relative_to(root).as_posix().lower())
        self.assertGreater(len(read), 100)
        self.assertEqual(sorted(read - kept), [])


if __name__ == "__main__":
    unittest.main()
