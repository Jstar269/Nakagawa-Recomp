# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Machine-checkable parity test between GNU Make (Makefile) and CMake (CMakeLists.txt).

Compares as sets the player's core sources, its own src/player sources and its include
search paths; checks that the named core sources and platform drivers are in both, that both
build and run the named native test targets, and that both link the same libraries. Also
verifies that _CRT_SECURE_NO_WARNINGS stays MSVC compiler noise suppression, never a switch
that selects code.
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import tempfile
from typing import ClassVar
import unittest
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from makefile_text import read_makefile  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent


def _find_gnu_make() -> str | None:
    if sys.platform == "darwin":
        return shutil.which("mingw32-make") or shutil.which("gmake") or shutil.which("make")
    return shutil.which("mingw32-make") or shutil.which("make")


def _darwin_wrap_choice(makefile_text: str) -> re.Match[str] | None:
    """The Makefile's Darwin link-option conditional that selects LD_GC_SECTIONS and the
    --wrap variables (there may be other posix-Darwin blocks, such as LINK_MAP_VALUE)."""
    pattern = r"^ifeq \(\$\(NK_TARGET_OS\)-\$\(HOST_KIND\),posix-Darwin\)\n(.*?)^else\n(.*?)^endif"
    return next((match for match in re.finditer(pattern, makefile_text, re.MULTILINE | re.DOTALL)
                 if "LD_GC_SECTIONS" in match.group(1)), None)

# The player's own target and the libraries whose PUBLIC include directories it inherits.
CMAKE_PLAYER_TARGET = "nakagawa_player"
# The TEST-ONLY minisign 2 (SLH-DSA-SHA2-128s) public key line of
# tests/native/test_nk_sig.c, which checks it; it signs nothing outside the tests.
TEST_ONLY_MINISIGN2_PUBLIC_KEY = "U0z7SEbtFknfl8IE+9TtdBSuyfqGxBStgKIL1LMB4q7hFr5uzBzoXoJQ"
# The TEST-ONLY minisign (Ed25519) public key line of tests/native/test_nk_sig.c; it signs
# nothing outside the tests.
TEST_ONLY_MINISIGN_PUBLIC_KEY = "RWSeDEzFopmm0LdwefFMjtRkQtZckksdhfycG9vMHzmHiu5pl16/wA81"
TEST_ONLY_KEY_COMMENT = "untrusted comment: minisign public key D0A699A2C54C0C9E"


def update_key_reader_cases() -> tuple[tuple[str, dict[str, str]], ...]:
    """Key files and the line each build's key reader takes from them ("" stops the
    build), per kind: "Ed" for the Ed25519 key, "SL" for the SLH-DSA one."""
    line, comment = TEST_ONLY_MINISIGN_PUBLIC_KEY, TEST_ONLY_KEY_COMMENT
    pq_line = TEST_ONLY_MINISIGN2_PUBLIC_KEY
    cases = {
        f"{comment}\r\n{line}\r\n": line,
        f"{comment}\n{line}": line,
        f"{line}\n": line,
        f"  {comment}\n{line}\n": line,
        f"{comment}\n": "",
        f"{comment}\n{line[:-1]}\n": "",
        f"{comment}\n{line}\n{line}\n": "",
        f"another comment\n{line}\n": "",
        f"{comment}\nRU{line[2:]}\n": "",
        f"{comment}\n{line[:-1]}!\n": "",
        # 56 base64 characters that decode, but to "E`" rather than "Ed".
        f"{comment}\nRWA{line[3:]}\n": "",
    }
    pq_cases = {
        f"{comment}\n{pq_line}\n": pq_line,
        f"{pq_line}": pq_line,
        f"{comment}\n{line}\n": "",
        f"{comment}\n{pq_line[:-1]}\n": "",
        f"{comment}\n{pq_line}\n{pq_line}\n": "",
        # 56 base64 characters that decode, but to "S@" rather than "SL".
        f"{comment}\nU0A{pq_line[3:]}\n": "",
    }
    return (("Ed", cases), ("SL", pq_cases))
CMAKE_PLAYER_LIBRARIES = ("nakagawa_core", "nk_update_sig")
# CMake adds this folder only for the generated version resource script; the Makefile
# passes it to windres as --include-dir, not to the C compiler.
CMAKE_RESOURCE_INCLUDE = "assets/brand"
CMAKE_SOURCE_PREFIX = "${CMAKE_CURRENT_SOURCE_DIR}/"


def make_player_sources(makefile_text: str) -> set[str]:
    """The src/player files the Makefile's PLAYER_SRCS names literally."""
    match = re.search(r"^PLAYER_SRCS\s*:=\s*(.+)$", makefile_text, re.MULTILINE)
    if match is None:
        raise AssertionError("PLAYER_SRCS not found in the Makefile text")
    return {word for word in match.group(1).split() if word.startswith("src/player/")}


def cmake_player_sources(cmake_text: str) -> set[str]:
    """The src/player files CMake's set(PLAYER_SOURCES ...) names literally."""
    match = re.search(r"set\(PLAYER_SOURCES\s+(.*?)\)", cmake_text, re.DOTALL)
    if match is None:
        raise AssertionError("set(PLAYER_SOURCES ...) not found in CMakeLists.txt")
    return {word for word in match.group(1).split() if word.startswith("src/player/")}


def make_player_includes(makefile_text: str) -> set[str]:
    """The repository directories PLAYER_INCLUDES passes as -I flags."""
    match = re.search(r"^PLAYER_INCLUDES\s*:=\s*(.+)$", makefile_text, re.MULTILINE)
    if match is None:
        raise AssertionError("PLAYER_INCLUDES not found in the Makefile text")
    return {word[2:] for word in match.group(1).split() if word.startswith("-I") and "$" not in word}


def cmake_player_includes(cmake_text: str) -> set[str]:
    """The repository directories the CMake player compiles with: its own include
    directories and the PUBLIC ones of the libraries it links."""
    dirs: set[str] = set()
    for target in (CMAKE_PLAYER_TARGET, *CMAKE_PLAYER_LIBRARIES):
        blocks = re.findall(rf"target_include_directories\({target}\s+(PUBLIC|PRIVATE)\s+(.*?)\)",
                            cmake_text, re.DOTALL)
        if not blocks:
            raise AssertionError(f"target_include_directories({target} ...) not found in CMakeLists.txt")
        for scope, body in blocks:
            if target != CMAKE_PLAYER_TARGET and scope != "PUBLIC":
                continue
            for word in body.split():
                word = word.strip('"')
                if word.startswith(CMAKE_SOURCE_PREFIX):
                    dirs.add(word[len(CMAKE_SOURCE_PREFIX):])
    dirs.discard(CMAKE_RESOURCE_INCLUDE)
    return dirs


RCHEEVOS_SOURCE_TREE = "third_party/rcheevos/src"


def make_rcheevos_sources(makefile_text: str, root: Path) -> set[str]:
    """The files Make's PLAYER_RCHEEVOS_SOURCES names, its $(wildcard ...) patterns expanded
    against root as GNU Make would."""
    match = re.search(r"^PLAYER_RCHEEVOS_SOURCES\s*:=\s*((?:.*\\\n)*.*)$", makefile_text,
                      re.MULTILINE)
    if match is None:
        raise AssertionError("PLAYER_RCHEEVOS_SOURCES not found in the Makefile text")
    body = match.group(1).replace("\\\n", " ")
    files: set[str] = set()
    for pattern in re.findall(r"\$\(wildcard\s+([^)]+)\)", body):
        for word in pattern.split():
            files.update(path.relative_to(root).as_posix() for path in root.glob(word))
    literal = re.sub(r"\$\(wildcard\s+[^)]+\)", " ", body)
    files.update(word for word in literal.split())
    return files


def cmake_rcheevos_sources(cmake_text: str) -> set[str]:
    """The files CMake's set(NK_RCHEEVOS_PLAYER_SOURCES ...) names."""
    match = re.search(r"set\(NK_RCHEEVOS_PLAYER_SOURCES\s+(.*?)\)", cmake_text, re.DOTALL)
    if match is None:
        raise AssertionError("set(NK_RCHEEVOS_PLAYER_SOURCES ...) not found in CMakeLists.txt")
    return set(match.group(1).split())


def make_disc_expand_opt(makefile_text: str) -> str | None:
    """The level the Makefile compiles the player's nk_disc_expand.c at, when it compiles that
    unit on its own and links it in place of the source in both player programs."""
    match = re.search(r"^PLAYER_DISC_EXPAND_OPT\s*\?=\s*(\S+)\s*$", makefile_text, re.MULTILINE)
    if match is None or "PLAYER_DISC_EXPAND_SRC := src/core/nk_disc_expand.c" not in makefile_text:
        return None
    for target in ("$(PLAYER_EXE):", "$(PLAYER_UI_TEST_EXE):"):
        start = makefile_text.find(f"\n{target} $(PLAYER_SRCS)")
        if start < 0:
            return None
        # The rule's commands: every line after its prerequisite line, up to the blank line.
        commands = makefile_text[start:makefile_text.find("\n\n", start)].split("\n")[2:]
        if not any("$(PLAYER_LINK_SRCS)" in line for line in commands):
            return None
        if any("$(PLAYER_SRCS)" in line for line in commands):
            return None
    return match.group(1)


def cmake_disc_expand_opt(cmake_text: str) -> str | None:
    """The level CMake gives src/core/nk_disc_expand.c through its source COMPILE_OPTIONS."""
    match = re.search(r"set_source_files_properties\(src/core/nk_disc_expand\.c\s+PROPERTIES\s+"
                      r"COMPILE_OPTIONS\s+(\S+)\)", cmake_text)
    return match.group(1) if match else None


# The Make variables whose files are the player's UI units, and the CMake lists that hold the
# same files (mk/nk_ui.mk and the "Keep this explicit source inventory in sync" block).
MAKE_UI_UNIT_LISTS = ("$(NK_UI_CORE_SRCS)", "$(NK_UI_EDGE_SRCS)", "src/ui/backend/nk_ui_sdlr.c",
                      "$(NK_UI_PLAYER_C5_SRCS)", "$(NK_UI_PLAYER_HOST_SRCS)")
CMAKE_UI_UNIT_LISTS = ("${NK_UI_CORE_SOURCES}", "${NK_UI_EDGE_SOURCES}", "${NK_UI_BACKEND_SOURCES}",
                       "${NK_UI_PLAYER_C5_SOURCES}", "${NK_UI_PLAYER_HOST_SOURCES}")
# Each player program and the UI objects it links: its own folder, compiled with its defines.
MAKE_UI_PROGRAMS = (
    ("$(PLAYER_EXE):", "$(PLAYER_UI_OBJS)", ""),
    ("$(PLAYER_UI_TEST_EXE):", "$(PLAYER_UI_TEST_OBJS)", "-DNK_PLAYER_UI_REGRESSION_TEST"),
    ("$(PLAYER_UI_PSEUDO_EXE):", "$(PLAYER_UI_PSEUDO_OBJS)", "$(PLAYER_UI_PSEUDO_DEFS)"),
)


def _make_rule(makefile_text: str, head: str) -> list[str] | None:
    """The rule whose first line starts with head: that line, then its recipe lines."""
    start = makefile_text.find(f"\n{head}")
    if start < 0:
        return None
    lines = makefile_text[start + 1:].split("\n")
    recipe_end = next((index for index, line in enumerate(lines[1:], 1) if not line.startswith("\t")),
                      len(lines))
    return lines[:recipe_end]


def make_ui_opt(makefile_text: str) -> list[str] | None:
    """The options the Makefile compiles the player's UI units with, when each player program
    links UI objects of its own that are compiled with those options and its defines, and no
    program compiles a UI source on its link line."""
    match = re.search(r"^NK_UI_OPT\s*\?=\s*(.+?)\s*$", makefile_text, re.MULTILINE)
    if match is None:
        return None
    if "\nPLAYER_UI_UNIT_SRCS := $(PLAYER_NK_UI_SRCS)\n" not in makefile_text:
        return None
    unit_list = re.search(r"^PLAYER_NK_UI_SRCS\s*:=\s*(.+)$", makefile_text, re.MULTILINE)
    if unit_list is None or tuple(unit_list.group(1).split()) != MAKE_UI_UNIT_LISTS:
        return None
    compile_line = re.search(r"^PLAYER_UI_UNIT_COMPILE\s*=\s*(.+)$", makefile_text, re.MULTILINE)
    if compile_line is None or not compile_line.group(1).startswith("$(CC) $(NK_UI_OPT) "):
        return None
    if "RUNTIME_OPT" in compile_line.group(1):
        return None
    link_srcs = re.search(r"^PLAYER_LINK_SRCS\s*=\s*(.+)$", makefile_text, re.MULTILINE)
    if link_srcs is None or not link_srcs.group(1).startswith(
            "$(filter-out $(PLAYER_DISC_EXPAND_SRC) $(PLAYER_UI_UNIT_SRCS),$(PLAYER_SRCS))"):
        return None
    for program, objects, defines in MAKE_UI_PROGRAMS:
        link_rule = _make_rule(makefile_text, f"{program} $(PLAYER_SRCS) {objects} ")
        if link_rule is None:
            return None
        link_command = " ".join(link_rule[1:])
        if f"{objects} $(PLAYER_LINK_SRCS)" not in link_command or "$(PLAYER_SRCS)" in link_command:
            return None
        object_rule = _make_rule(makefile_text, f"{objects}: ")
        if object_rule is None:
            return None
        commands = [line for line in object_rule[1:] if "$(PLAYER_UI_UNIT_COMPILE)" in line]
        if len(commands) != 1 or " -c $< -o $@" not in commands[0]:
            return None
        if commands[0].split("$(PLAYER_UI_UNIT_COMPILE)")[1].split(" -c ")[0].strip() != defines:
            return None
    return match.group(1).split()


def cmake_ui_opt(cmake_text: str) -> list[str] | None:
    """The options CMake gives the same UI units through their source COMPILE_OPTIONS."""
    options = re.search(r"^set\(NK_UI_COMPILE_OPTIONS\s+([^)]+)\)$", cmake_text, re.MULTILINE)
    applied = re.search(r"set_source_files_properties\(\s*([^)]*?)\s+PROPERTIES\s+COMPILE_OPTIONS\s+"
                        r"\"\$\{NK_UI_COMPILE_OPTIONS\}\"\)", cmake_text)
    if options is None or applied is None:
        return None
    if not set(CMAKE_UI_UNIT_LISTS) <= set(applied.group(1).split()):
        return None
    return options.group(1).split()


def ui_selftest_compiles(makefile_text: str) -> list[str]:
    """Every compile command of a UI selftest that builds the nk_ui core from source: the
    whole command, its continuation lines joined."""
    joined = makefile_text.replace("\\\n", " ")
    return [line for line in joined.split("\n")
            if "$(CC) -std=c99" in line
            and ("$(NK_UI_CORE_SRCS)" in line or "$(NK_UI_NATIVE_CORE_SRCS)" in line or "$$host_srcs" in line)]


def effective_ui_flags(command: str) -> tuple[str | None, str | None]:
    """The optimisation level and the floating-point contraction setting a compile command ends
    up with: the last of each wins, as the compiler reads them."""
    level = contraction = None
    for token in command.split():
        if re.fullmatch(r"-O(\d|s|g|fast)?", token):
            level = token
        elif token.startswith("-ffp-contract="):
            contraction = token
    return level, contraction


def title_objects_without_fp_contract(cmake_text: str) -> list[str]:
    """The targets nk_add_title_runtime compiles that do not end up with -ffp-contract=off: all the
    options a target gets, in order, must hold ${fp_contract} with nothing but the visibility after
    it, since a later -ffp-contract or -ffast-math, or a variable that holds one, would win."""
    body = cmake_text.split("function(nk_add_title_runtime ", 1)[1].split("\nendfunction()", 1)[0]
    if re.findall(r"set\(fp_contract ([^)]*)\)", body) != ["-ffp-contract=off"]:
        return ["fp_contract"]
    targets = re.findall(r"add_library\((\$\{target\}\w*) (?:OBJECT|SHARED)", body)
    options: dict[str, list[str]] = {target: [] for target in targets}
    for name, words in re.findall(r"target_compile_options\((\$\{target\}\w*) PRIVATE([^)]*)\)", body):
        options[name] += words.split()
    return [target for target, words in options.items()
            if "${fp_contract}" not in words
            or set(words[words.index("${fp_contract}") + 1:]) - {"${fp_contract}", "${elf_visibility}"}]


#: Prints 0 where a*b + c rounds after the multiply and after the add, and 2^-24 where the two are
#: joined: a*a is 1 + 2^-11 + 2^-24, whose last term the multiply's own rounding drops. "split"
#: has the two operations in two statements, which GCC joins and Clang does not.
ROUNDING_PROGRAM = """
#include <stdio.h>
static volatile float a = 0x1.001p0f, c = -0x1.002p0f;
static __attribute__((noinline)) float expression(float x, float y, float z) { return x * y + z; }
static __attribute__((noinline)) float split(float x, float y, float z) {
    float product = x * y;
    return product + z;
}
int main(void) {
    printf("%a %a\\n", (double)expression(a, a, c), (double)split(a, a, c));
    return 0;
}
"""


def make_effective_ui_commands(make: str, assignments: list[str], build_root: str) -> dict[str, str]:
    """Each player UI object's compile command as Make would run it with every object rebuilt
    (a dry run), keyed by the source it compiles. The command is what Make expands from the
    effective options, not the text of the Makefile."""
    common = ["--no-print-directory", "NK_INFO_ONLY=1", "GAME_NAME=probe",
              f"PYTHON={Path(sys.executable).as_posix()}"]
    listing = subprocess.run(
        [make, "-s", *common, f"BUILD_ROOT={build_root}", *assignments,
         "--eval=nkprint:;@echo $(PLAYER_UI_OBJS) $(PLAYER_UI_TEST_OBJS)", "nkprint"],
        cwd=ROOT, capture_output=True, text=True, timeout=120, check=True)
    objects = listing.stdout.split()
    dry = subprocess.run([make, "-n", "-B", "-o", "player-vulkan-check", "-o", "sdl3-check",
                          *common, f"BUILD_ROOT={build_root}", *assignments, *objects],
                         cwd=ROOT, capture_output=True, text=True, timeout=120, check=True)
    commands: dict[str, str] = {}
    for line in dry.stdout.splitlines():
        found = re.search(r" -c (\S+\.c) -o (\S+\.o)", line)
        if found:
            commands[f"{found.group(2)}"] = line
    return commands


class BuildSystemParityTests(unittest.TestCase):
    def setUp(self) -> None:
        self.makefile_text = read_makefile(ROOT)
        self.cmake_text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")

    def test_disc_identity_unit_is_optimised_in_both(self) -> None:
        """Adding a disc image hashes every byte of it in nk_disc_expand.c; the player's RUNTIME_OPT
        default is -O0, so both build systems compile that one unit at the same optimised level."""
        make_level = make_disc_expand_opt(self.makefile_text)
        cmake_level = cmake_disc_expand_opt(self.cmake_text)
        self.assertIn(make_level, ("-O1", "-O2", "-O3"),
                      "the Makefile does not compile the player's nk_disc_expand.c at its own optimised level")
        self.assertEqual(make_level, cmake_level,
                         "Make and CMake compile src/core/nk_disc_expand.c at different levels")

    def test_disc_identity_level_comparison_sees_a_one_sided_change(self) -> None:
        """The comparison above can fail: a level changed in one build file only differs."""
        mutated = self.cmake_text.replace("COMPILE_OPTIONS -O2)", "COMPILE_OPTIONS -O1)")
        self.assertNotEqual(mutated, self.cmake_text)
        self.assertNotEqual(make_disc_expand_opt(self.makefile_text), cmake_disc_expand_opt(mutated))
        unlinked = self.makefile_text.replace("$(PLAYER_LINK_SRCS)", "$(PLAYER_SRCS)")
        self.assertIsNone(make_disc_expand_opt(unlinked))

    def test_ui_units_are_optimised_in_both(self) -> None:
        """Layout, text measuring, the draw list and the waves run on every launcher frame
        (#4027), so both build systems compile the UI units at one optimised level, apart from
        the player's RUNTIME_OPT, and neither lets the level fuse floating-point operations."""
        make_options = make_ui_opt(self.makefile_text)
        cmake_options = cmake_ui_opt(self.cmake_text)
        self.assertIsNotNone(make_options, "the Makefile does not build the player's UI units as "
                             "objects of each program at NK_UI_OPT")
        assert make_options is not None
        self.assertIn(make_options[0], ("-O1", "-O2", "-O3"))
        self.assertIn("-ffp-contract=off", make_options)
        self.assertEqual(make_options, cmake_options,
                         "Make and CMake compile the UI units with different options")

    def test_ui_unit_comparison_sees_a_one_sided_change(self) -> None:
        """The comparison above can fail: an option changed in one build file only differs, and
        a program that goes back to compiling the UI sources on its link line is not counted."""
        self.assertIsNotNone(make_ui_opt(self.makefile_text))
        self.assertIsNotNone(cmake_ui_opt(self.cmake_text))
        mutated = self.cmake_text.replace("set(NK_UI_COMPILE_OPTIONS -O2 -ffp-contract=off)",
                                          "set(NK_UI_COMPILE_OPTIONS -O2)")
        self.assertNotEqual(mutated, self.cmake_text)
        self.assertNotEqual(make_ui_opt(self.makefile_text), cmake_ui_opt(mutated))
        unlisted = self.cmake_text.replace("${NK_UI_PLAYER_C5_SOURCES} ${NK_UI_PLAYER_HOST_SOURCES} ",
                                           "${NK_UI_PLAYER_HOST_SOURCES} ")
        self.assertNotEqual(unlisted, self.cmake_text)
        self.assertIsNone(cmake_ui_opt(unlisted))
        for program, objects, defines in MAKE_UI_PROGRAMS:
            with self.subTest(program=program):
                relinked = self.makefile_text.replace(f"{objects} $(PLAYER_LINK_SRCS)", "$(PLAYER_LINK_SRCS)")
                self.assertNotEqual(relinked, self.makefile_text)
                self.assertIsNone(make_ui_opt(relinked))
                if defines:
                    bare = self.makefile_text.replace(f"$(PLAYER_UI_UNIT_COMPILE) {defines} -c",
                                                      "$(PLAYER_UI_UNIT_COMPILE) -c")
                    self.assertNotEqual(bare, self.makefile_text)
                    self.assertIsNone(make_ui_opt(bare))
        unfiltered = self.makefile_text.replace(
            "$(filter-out $(PLAYER_DISC_EXPAND_SRC) $(PLAYER_UI_UNIT_SRCS),$(PLAYER_SRCS))",
            "$(filter-out $(PLAYER_DISC_EXPAND_SRC),$(PLAYER_SRCS))")
        self.assertNotEqual(unfiltered, self.makefile_text)
        self.assertIsNone(make_ui_opt(unfiltered))
        slow = self.makefile_text.replace("PLAYER_UI_UNIT_COMPILE = $(CC) $(NK_UI_OPT) ",
                                          "PLAYER_UI_UNIT_COMPILE = $(CC) $(RUNTIME_OPT) ")
        self.assertNotEqual(slow, self.makefile_text)
        self.assertIsNone(make_ui_opt(slow))

    def test_ui_golden_selftests_build_at_the_ui_level(self) -> None:
        """The draw-list goldens are compared by selftests that compile the nk_ui core from
        source; each builds at NK_UI_OPT, so the goldens hold for the code the player runs."""
        compiles = ui_selftest_compiles(self.makefile_text)
        self.assertGreaterEqual(len(compiles), 12)
        for command in compiles:
            self.assertIn("$(CC) -std=c99 $(NK_UI_OPT) ", command)
        dropped = self.makefile_text.replace("$(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror \\\n"
                                             "\t\t-Isrc/core -Isrc/player -Isrc/ui -Isrc/player/ui",
                                             "$(CC) -std=c99 -Wall -Wextra -Wpedantic -Werror \\\n"
                                             "\t\t-Isrc/core -Isrc/player -Isrc/ui -Isrc/player/ui")
        self.assertNotEqual(dropped, self.makefile_text)
        self.assertTrue(any("$(NK_UI_OPT)" not in command for command in ui_selftest_compiles(dropped)))

    def test_effective_flags_read_the_last_option(self) -> None:
        """A later option wins, so a per-source override after the group's is seen."""
        self.assertEqual(effective_ui_flags("gcc -O2 -ffp-contract=off -c a.c"), ("-O2", "-ffp-contract=off"))
        self.assertEqual(effective_ui_flags("gcc -O2 -ffp-contract=off -O0 -c a.c"), ("-O0", "-ffp-contract=off"))
        self.assertEqual(effective_ui_flags("gcc -O2 -ffp-contract=off -ffp-contract=fast -c a.c"),
                         ("-O2", "-ffp-contract=fast"))
        self.assertEqual(effective_ui_flags("gcc -c a.c"), (None, None))

    def test_every_ui_unit_compiles_at_the_same_effective_flags_in_make_and_cmake(self) -> None:
        """What each build system would run for each UI unit, not the text that sets it: Make's
        dry-run command for every UI object of the player and its UI test, and CMake's compile
        database for every target that compiles those sources, all end with one level and with
        contraction off, so an override of a single unit (the waves, the costliest) is seen."""
        make = _find_gnu_make()
        cmake = shutil.which("cmake")
        if not make or not cmake:
            self.skipTest("GNU Make and CMake are required")
        make_options = make_ui_opt(self.makefile_text)
        self.assertIsNotNone(make_options)
        assert make_options is not None
        wanted = (make_options[0], "-ffp-contract=off")
        generator = "MinGW Makefiles" if sys.platform == "win32" else "Unix Makefiles"
        with tempfile.TemporaryDirectory(prefix="nk-uiflags-") as tmp:
            build_root = Path(tmp).resolve().as_posix()
            commands = make_effective_ui_commands(make, [], build_root)
            self.assertGreaterEqual(len(commands), 2 * 30, sorted(commands))
            for obj, command in commands.items():
                with self.subTest(make_object=obj):
                    self.assertEqual(effective_ui_flags(command), wanted, command)
            cmake_dir = Path(tmp) / "cmake"
            # This test only generates compile commands. Give CMake its fallback link name
            # so it can still generate the player target on hosts without the SDL3 package.
            configured = subprocess.run(
                [cmake, "-S", str(ROOT), "-B", str(cmake_dir), "-G", generator,
                 "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON", "-DNK_BOOTSTRAP_SDL3=OFF",
                 "-DSDL3_LIBRARIES=SDL3"],
                capture_output=True, text=True, timeout=600)
            self.assertEqual(configured.returncode, 0, configured.stdout + configured.stderr)
            database = json.loads((cmake_dir / "compile_commands.json").read_text(encoding="utf-8"))
        units = {re.search(r" -c (\S+\.c) -o ", command).group(1)  # type: ignore[union-attr]
                 for command in commands.values()}
        # The database includes generated sources outside the checkout. Match
        # the known UI files by absolute path before comparing their commands.
        ui_paths = {(ROOT / unit).resolve(): unit for unit in units}
        by_unit: dict[str, list[str]] = {}
        for entry in database:
            relative = ui_paths.get((Path(entry["directory"]) / entry["file"]).resolve())
            if relative is not None:
                by_unit.setdefault(relative, []).append(entry.get("command") or " ".join(entry["arguments"]))
        self.assertEqual(set(by_unit), units, "CMake does not compile these UI units")
        for unit, unit_commands in sorted(by_unit.items()):
            for command in unit_commands:
                with self.subTest(cmake_unit=unit):
                    self.assertEqual(effective_ui_flags(command), wanted, command)
            self.assertTrue(any("nakagawa_player.dir" in command for command in unit_commands),
                            f"the player target does not compile {unit}")

    def test_every_runtime_and_generated_object_rounds_after_each_operation(self) -> None:
        """#5863: arm64 has a joined multiply-add, which rounds once where x86-64 rounds twice.
        Make's own command for every runtime, GE, portable-core and generated object (C and the
        LLVM route's shim) ends with contraction off, a caller's own flags notwithstanding."""
        make = self._ui_make_tool()
        caller = [f"{name}=-O2 -Isrc/rt -ffp-contract=fast"
                  for name in ("CFLAGS", "GE_CFLAGS", "RECOMP_FLAGS", "PORTABLE_CORE_CFLAGS")]
        with tempfile.TemporaryDirectory(prefix="nk-fp-contract-") as tmp:
            root = Path(tmp).resolve()
            title = root / "title"
            title.mkdir()
            for name in ("probe_recomp.c", "probe_recomp_0.c", "probe_recomp_1.ll",
                         "probe_recomp_funcs.h", "nk_lib_0.c"):
                (title / name).write_bytes(b"")
            objects = [(title / name).as_posix() for name in
                       ("probe_recomp.o", "probe_recomp_0.o", "llvm_abi.bc", "nk_lib_0.o", "vfpu_fuzz.o")]
            for assignments in ([], caller):
                with self.subTest(assignments=assignments):
                    dry = subprocess.run(
                        [make, "-n", "--no-print-directory", "GAME_NAME=probe", "NK_AOT_PREGENERATED=1",
                         "VFPU_FUZZ_PREGENERATED=1",
                         f"BUILD_ROOT={root.as_posix()}", f"BUILD_DIR={title.as_posix()}", *assignments,
                         "runtime-objects", "portable-core-objects", *objects],
                        cwd=ROOT, capture_output=True, text=True, timeout=300)
                    self.assertEqual(dry.returncode, 0, dry.stdout[-2000:] + dry.stderr[-2000:])
                    commands = [line for line in dry.stdout.replace("\\\n", " ").splitlines()
                                if re.search(r" -c \S+\.c -o \S+", line)]
                    self.assertGreater(len(commands), 120)
                    for source in ("src/rt/ge.c", "src/rt/guest_interp.c", "src/rt/llvm_abi.c",
                                   "src/rt/vfpu_fuzz.c", "probe_recomp.c", "probe_recomp_0.c", "nk_lib_0.c"):
                        self.assertTrue(any(f"{source} -o" in line for line in commands), source)
                    self.assertEqual([line for line in commands
                                      if effective_ui_flags(line)[1] != "-ffp-contract=off"], [])

    def test_cmake_and_the_3ds_build_round_after_each_operation_too(self) -> None:
        self.assertEqual(title_objects_without_fp_contract(self.cmake_text), [])
        for suffix in ("_rt", "_ge", "_atrac", "_h264", "_h264_api", "_gen", ""):
            target = "${target}" + suffix
            for changed in ("", "${fp_contract} -ffp-contract=fast", "${fp_contract} ${recomp_flags}"):
                with self.subTest(target=target, changed=changed):
                    text, count = re.subn(
                        "(" + re.escape(f"target_compile_options({target} PRIVATE")
                        + r"[^)]*?)\$\{fp_contract\}", r"\1" + changed,
                        self.cmake_text)
                    self.assertEqual(count, 1)
                    self.assertEqual(title_objects_without_fp_contract(text), [target])
        lite = (ROOT / "mk" / "lite_3ds.mk").read_text(encoding="utf-8").replace("\\\n", " ")
        flags = re.search(r"^LITE_CFLAGS := (.*)$", lite, re.MULTILINE)
        self.assertIsNotNone(flags)
        assert flags is not None
        self.assertIn("$(FP_CONTRACT_FLAG)", flags.group(1).split())
        compiles = [line for line in lite.splitlines() if ' -c "$<"' in line]
        self.assertEqual(len(compiles), 2)
        for line in compiles:
            self.assertIn("$(LITE_CFLAGS)", line)

    def _rounding(self, compiler: list[str], runner: list[str]) -> None:
        """Run ROUNDING_PROGRAM built with the runtime's and the generated code's own flags at -O2
        (GCC joins from there on, Clang from -O0), and once with contraction on, which must show
        that the values can tell."""
        info = subprocess.run(
            [self._ui_make_tool(), "-s", "--no-print-directory", "NK_INFO_ONLY=1", "GAME_NAME=probe",
             "RUNTIME_OPT=-O2", "RECOMP_OPT=-O2", "compiler-info"],
            cwd=ROOT, capture_output=True, text=True, timeout=120, check=True)
        settings = dict(line.split("=", 1) for line in info.stdout.splitlines() if "=" in line)
        with tempfile.TemporaryDirectory(prefix="nk-rounding-") as tmp:
            source, program = Path(tmp) / "rounding.c", Path(tmp) / "rounding.exe"
            source.write_text(ROUNDING_PROGRAM, encoding="ascii", newline="\n")

            def printed(flags: list[str]) -> list[str]:
                built = subprocess.run([*compiler, *flags, str(source), "-o", str(program)],
                                       cwd=ROOT, capture_output=True, text=True, timeout=120)
                self.assertEqual(built.returncode, 0, built.stderr)
                return subprocess.run([*runner, str(program)], capture_output=True, text=True,
                                      timeout=60, check=True).stdout.split()

            self.assertEqual(printed(["-O2", "-ffp-contract=fast"])[0], "0x1p-24")
            for name in ("CFLAGS", "GE_CFLAGS", "RECOMP_FLAGS"):
                with self.subTest(flags=name):
                    # Only the options that decide the arithmetic; the include paths are the host's.
                    flags = [word for word in settings[name].split()
                             if re.match(r"-O|-f(?!track-macro|no-var-tracking)|-m", word)]
                    self.assertEqual(printed(flags), ["0x0p+0", "0x0p+0"], flags)

    def test_a_multiply_and_an_add_round_twice_on_arm64(self) -> None:
        if platform.machine().lower() in ("aarch64", "arm64"):
            self._rounding([os.environ.get("CC") or "gcc"], [])
            return
        cross, emulator = shutil.which("aarch64-linux-gnu-gcc"), shutil.which("qemu-aarch64")
        if not cross or not emulator:
            self.skipTest("this host is not arm64 and has no aarch64-linux-gnu-gcc with qemu-aarch64")
        self._rounding([cross, "-static"], [emulator])

    def test_a_multiply_and_an_add_round_twice_on_x86_with_fma(self) -> None:
        """The project's x86-64 baseline has no joined operation, so the flag shows nothing there;
        -mfma gives the same compiler one, and the rule must still hold."""
        cpuinfo = Path("/proc/cpuinfo")
        if not cpuinfo.is_file() or " fma " not in cpuinfo.read_text(encoding="utf-8"):
            self.skipTest("no x86-64 processor with FMA that /proc/cpuinfo names")
        self._rounding([os.environ.get("CC") or "gcc", "-mfma"], [])

    # Every input of the UI objects' compile command that a build can change without touching a
    # source: (name, the two settings, the object sets a change must rebuild). The list comes from
    # the command itself (PLAYER_UI_UNIT_COMPILE and what each program adds to it): NK_UI_OPT, the
    # compiler (CC), the defines of PLAYER_NK_UI_DEFS (SDL3_TTF_AVAILABLE decides one, the identity
    # defines are the player's identity stamp's), PLAYER_INCLUDES, and the pseudo-launcher's own
    # defines. test_ui_stamp_hashes_the_whole_compile_command checks the command against the hashed
    # text, so an input added to the command without being listed here fails there.
    UI_OBJECT_INPUTS: ClassVar[tuple[tuple[str, tuple[str, str], tuple[str, ...]], ...]] = (
        ("NK_UI_OPT", ("NK_UI_OPT=-O2 -ffp-contract=off", "NK_UI_OPT=-O1"), ("ui", "ui-test", "ui-pseudo")),
        ("SDL3_TTF_AVAILABLE", ("SDL3_TTF_AVAILABLE=no", "SDL3_TTF_AVAILABLE=yes"),
         ("ui", "ui-test", "ui-pseudo")),
        ("PLAYER_UI_PSEUDO_DIR (a define of the pseudo-launcher only)",
         ("PLAYER_UI_PSEUDO_DIR=@ROOT@/pseudo-a", "PLAYER_UI_PSEUDO_DIR=@ROOT@/pseudo-b"), ("ui-pseudo",)),
    )

    def _ui_make_tool(self) -> str:
        make = _find_gnu_make()
        if make is None:
            self.skipTest("GNU Make is required")
        if not (shutil.which("gcc") or shutil.which("cc")):
            self.skipTest("TOOLCHAIN_MISSING: no C compiler on PATH")
        return make

    def test_player_links_fit_the_windows_command_limit_with_a_long_build_root(self) -> None:
        make = self._ui_make_tool()
        exe_ext = ".exe" if os.name == "nt" else ""
        programs = (
            ("nakagawa_player", "ui", "player-link.rsp"),
            ("nakagawa_player_ui_test", "ui-test", "player-ui-test-link.rsp"),
            ("nakagawa_player_ui_pseudo_test", "ui-pseudo", "player-ui-pseudo-link.rsp"),
        )
        with tempfile.TemporaryDirectory(prefix="nk-player-link-") as tmp:
            root = Path(tmp) / ("long-build-root-" * 6)
            root.mkdir()
            build_root = root.resolve().as_posix()
            targets = [f"{build_root}/{name}{exe_ext}" for name, _, _ in programs]
            dry = subprocess.run(
                [make, "--no-print-directory", "-n", "-o", "player-vulkan-check", "-o", "sdl3-check",
                 "NK_INFO_ONLY=1", "GAME_NAME=probe", f"BUILD_ROOT={build_root}",
                 f"PYTHON={Path(sys.executable).as_posix()}", *targets],
                cwd=ROOT, capture_output=True, text=True, timeout=120)
            self.assertEqual(dry.returncode, 0, dry.stdout + dry.stderr)
            commands = dry.stdout.splitlines()
            for target, (_, folder, response_name) in zip(targets, programs, strict=True):
                with self.subTest(program=Path(target).name):
                    links = [line for line in commands if line.endswith(f" -o {target}")]
                    self.assertEqual(len(links), 1, links)
                    self.assertLessEqual(len(links[0]), 8191)
                    self.assertIn(f"@{build_root}/{response_name}", links[0])
                    inputs = (root / response_name).read_text(encoding="utf-8").split()
                    object_dir = f"{build_root}/player-objects/{folder}/"
                    objects = [command.rpartition(" -o ")[2] for command in commands
                               if f" -o {object_dir}" in command]
                    self.assertGreaterEqual(len(objects), 30)
                    self.assertEqual(inputs[:len(objects)], objects)
                    self.assertIn("src/player/main.c", inputs)

    def test_title_compile_inputs_do_not_write_player_ui_build_files(self) -> None:
        make = self._ui_make_tool()
        with tempfile.TemporaryDirectory(prefix="nk-title-without-player-") as tmp:
            root = Path(tmp).resolve()
            build_root = root.as_posix()
            title_dir = root / "title"
            prepared = subprocess.run(
                [make, "--no-print-directory", "GAME_NAME=probe", f"BUILD_ROOT={build_root}",
                 f"BUILD_DIR={title_dir.as_posix()}", f"PYTHON={Path(sys.executable).as_posix()}",
                 "compile-inputs"],
                cwd=ROOT, capture_output=True, text=True, timeout=120)
            self.assertEqual(prepared.returncode, 0, prepared.stdout + prepared.stderr)
            self.assertTrue((title_dir / "sr_title_config.h").is_file())
            player_files = [file.relative_to(root).as_posix() for file in root.rglob("*")
                            if file.name.startswith(".player-ui-")
                            or (file.name.startswith("player-") and file.suffix == ".rsp")]
            self.assertEqual(player_files, [])

    def test_display_smoke_player_rebuilds_ui_when_profile_changes(self) -> None:
        make = self._ui_make_tool()
        for goals in (["display-smoke-player"], ["compile-inputs", "display-smoke-player"]):
            with self.subTest(goals=goals), tempfile.TemporaryDirectory(prefix="nk-display-profile-") as tmp:
                root = Path(tmp).resolve()
                build_root = root.as_posix()
                title_dir = root / "title"
                waves = root / "player-objects/ui/src/ui/nk_ui_waves.o"
                command = [make, "--no-print-directory", "-o", "player-vulkan-check", "-o", "sdl3-check",
                           "-o", "display-smoke-run", "GAME_NAME=probe", f"BUILD_ROOT={build_root}",
                           f"BUILD_DIR={title_dir.as_posix()}", f"PYTHON={Path(sys.executable).as_posix()}"]
                built = subprocess.run([*command, "NK_UI_OPT=-O2", waves.as_posix()], cwd=ROOT,
                                       capture_output=True, text=True, timeout=120)
                self.assertEqual(built.returncode, 0, built.stdout + built.stderr)

                plan = [*command, "-n", "NK_UI_OPT=-O1", *goals]
                if sys.platform == "win32":
                    earlier = waves.read_bytes()
                    with waves.open("rb"):
                        blocked = subprocess.run(plan, cwd=ROOT, capture_output=True, text=True, timeout=120)
                        self.assertNotEqual(blocked.returncode, 0, "planned a link with a stale UI object")
                        self.assertIn("PermissionError", blocked.stderr)
                        self.assertIn("Could not install player UI compile profile", blocked.stderr)
                        self.assertNotIn("/player-link.rsp", blocked.stdout)
                        self.assertEqual(waves.read_bytes(), earlier)

                rebuilt = subprocess.run(plan, cwd=ROOT, capture_output=True, text=True, timeout=120)
                self.assertEqual(rebuilt.returncode, 0, rebuilt.stderr)
                self.assertEqual(self._ui_recompiled(rebuilt, build_root), {"ui"})
                entries = (root / ".player-ui-flags-entries").read_text(encoding="utf-8").splitlines()
                self.assertIn("-O1", entries[0].split())
                self.assertFalse((title_dir / ".player-ui-flags-entries").exists())

    def _ui_make_run(self, make: str, build_root: str, assignments: list[str], *, dry: bool = False,
                     force: bool = False) -> subprocess.CompletedProcess:
        goals = [f"{build_root}/player-objects/{folder}/src/ui/nk_ui_waves.o"
                 for folder in ("ui", "ui-test", "ui-pseudo")]
        # A commit between Make invocations changes the player identity stamp
        # and would rebuild all three objects even with identical flags (#4421).
        command = [make, "--no-print-directory", "-o", "player-vulkan-check", "-o", "sdl3-check",
                   "SR_SOURCE_COMMIT=0123456789abcdef0123456789abcdef01234567", "SOURCE_DATE_EPOCH=1700000000",
                   "GAME_NAME=probe", f"BUILD_ROOT={build_root}", f"BUILD_DIR={build_root}/title",
                   f"PYTHON={Path(sys.executable).as_posix()}",
                   *(["-n"] if dry else []), *(["-B"] if force else []),
                   *[item.replace("@ROOT@", build_root) for item in assignments], *goals]
        return subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=600)

    @staticmethod
    def _ui_recompiled(proc: subprocess.CompletedProcess, build_root: str) -> set[str]:
        """The object folders whose waves object a run compiles."""
        folders = set()
        for line in proc.stdout.splitlines():
            found = re.search(r" -c src/ui/nk_ui_waves\.c -o \S*/player-objects/([\w-]+)/src/ui/nk_ui_waves\.o",
                              line)
            if found:
                folders.add(found.group(1))
        return folders

    def test_changed_ui_object_inputs_rebuild_every_program_that_has_them(self) -> None:
        """An object does not depend on the command it was compiled with, so the command is a
        stamp: for each input a build can change, objects built under one setting are rebuilt under
        the other, and again when it goes back, in the folders that have the input (the player's, the
        UI test's, the pseudo-launcher's; one stamp invalidates all three), and a build under unchanged settings has nothing to do."""
        make = self._ui_make_tool()
        for name, (first, second), expected in self.UI_OBJECT_INPUTS:
            with self.subTest(input=name), tempfile.TemporaryDirectory(prefix="nk-uistamp-") as tmp:
                build_root = Path(tmp).resolve().as_posix()
                built = self._ui_make_run(make, build_root, [first])
                self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                self.assertEqual(self._ui_recompiled(built, build_root), {"ui", "ui-test", "ui-pseudo"})
                self.assertEqual(self._ui_recompiled(self._ui_make_run(make, build_root, [first], dry=True),
                                                     build_root), set(), "a build under the same settings rebuilt")
                other = self._ui_make_run(make, build_root, [second])
                self.assertEqual(other.returncode, 0, other.stdout + other.stderr)
                self.assertLessEqual(set(expected), self._ui_recompiled(other, build_root))
                self.assertEqual(self._ui_recompiled(self._ui_make_run(make, build_root, [second], dry=True),
                                                     build_root), set(), "a build under the same settings rebuilt")
                back = self._ui_make_run(make, build_root, [first], dry=True)
                self.assertLessEqual(set(expected), self._ui_recompiled(back, build_root),
                                 f"the objects built under {second} would be kept when it goes back to {first}")

    def test_changed_ui_header_rebuilds_each_program(self) -> None:
        """A header in GCC's dependency file rebuilds all three copies without changing the flags."""
        make = self._ui_make_tool()
        with tempfile.TemporaryDirectory(prefix="nk-uiheader-") as tmp:
            build_root = Path(tmp).resolve().as_posix()
            header = Path(tmp) / "waves-fixture.h"
            header.write_text("#define NK_UI_TEST_HEADER 1\n", encoding="ascii")
            options = ["NK_UI_OPT=-O2 -ffp-contract=off -include @ROOT@/waves-fixture.h"]
            folders = {"ui", "ui-test", "ui-pseudo"}
            built = self._ui_make_run(make, build_root, options)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            self.assertEqual(self._ui_recompiled(built, build_root), folders)
            idle = self._ui_make_run(make, build_root, options, dry=True)
            self.assertEqual(idle.returncode, 0, idle.stdout + idle.stderr)
            self.assertEqual(self._ui_recompiled(idle, build_root), set())

            newest_object = max(
                (Path(tmp) / "player-objects" / folder / "src/ui/nk_ui_waves.o").stat().st_mtime_ns
                for folder in folders
            )
            header.write_text("#define NK_UI_TEST_HEADER 2\n", encoding="ascii")
            modified = max(header.stat().st_mtime_ns, newest_object + 1_000_000)
            os.utime(header, ns=(modified, modified))
            rebuilt = self._ui_make_run(make, build_root, options)
            self.assertEqual(rebuilt.returncode, 0, rebuilt.stdout + rebuilt.stderr)
            self.assertEqual(self._ui_recompiled(rebuilt, build_root), folders, rebuilt.stdout + rebuilt.stderr)

    def test_ui_objects_require_the_requested_profile_on_windows(self) -> None:
        if sys.platform != "win32":
            self.skipTest("Windows refuses to unlink an open object")
        make = self._ui_make_tool()
        with tempfile.TemporaryDirectory(prefix="nk-uilock-") as tmp:
            build_root = Path(tmp).resolve().as_posix()
            built = self._ui_make_run(make, build_root, ["NK_UI_OPT=-O2"])
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            waves = Path(tmp) / "player-objects/ui/src/ui/nk_ui_waves.o"
            earlier = waves.read_bytes()
            with waves.open("rb"):
                blocked = self._ui_make_run(make, build_root, ["NK_UI_OPT=-O1"])
                self.assertNotEqual(blocked.returncode, 0, blocked.stdout + blocked.stderr)
                self.assertIn("PermissionError", blocked.stderr)
                self.assertEqual(waves.read_bytes(), earlier)
            retried = self._ui_make_run(make, build_root, ["NK_UI_OPT=-O1"])
            self.assertEqual(retried.returncode, 0, retried.stdout + retried.stderr)
            self.assertEqual(self._ui_recompiled(retried, build_root), {"ui", "ui-test", "ui-pseudo"})

    def test_ui_stamp_hashes_the_whole_compile_command(self) -> None:
        """The stamp's text is the command each program's UI objects are compiled with, whatever
        it is made of: the part of the command Make runs before ' -c' (but for the dependency-file
        names) is the hashed entry of that program, so an input that is in the command and not in
        the stamp fails here, whatever input it is."""
        make = self._ui_make_tool()

        def normal(text: str) -> str:
            return " ".join(re.sub(r"-MF\s+(?:[^\s-]\S*\s+)?-MT\s+(?:[^\s-]\S*\s*)?", "", text).split())

        with tempfile.TemporaryDirectory(prefix="nk-uistamp-") as tmp:
            build_root = Path(tmp).resolve().as_posix()
            built = self._ui_make_run(make, build_root, [])
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            self.assertFalse((Path(build_root) / "title" / ".player-ui-flags-entries").exists())
            entries = {}
            for line in (Path(build_root) / ".player-ui-flags-entries").read_text(
                    encoding="utf-8").splitlines():
                key, _, value = line.partition("=")
                entries[key] = normal(value)
            self.assertEqual(set(entries), {"PLAYER", "TEST", "PSEUDO"})
            forced = self._ui_make_run(make, build_root, [], dry=True, force=True)
            self.assertEqual(forced.returncode, 0, forced.stdout + forced.stderr)
            commands = {}
            for line in forced.stdout.splitlines():
                found = re.search(r"^(.*?) -c src/ui/nk_ui_waves\.c -o \S*/player-objects/([\w-]+)/", line)
                if found:
                    commands[found.group(2)] = normal(found.group(1))
            self.assertEqual(set(commands), {"ui", "ui-test", "ui-pseudo"}, forced.stdout)
            for folder, key in (("ui", "PLAYER"), ("ui-test", "TEST"), ("ui-pseudo", "PSEUDO")):
                with self.subTest(program=key):
                    self.assertEqual(commands[folder], entries[key])

    def test_disc_expand_malloc_wrap_is_conditional_in_both(self) -> None:
        """test_disc_expand's failing-allocator case links with -Wl,--wrap=malloc, which Apple's
        ld64 and MSVC's linker lack: Make adds it only off a Mac (DISC_EXPAND_WRAP_MALLOC, chosen
        beside LD_GC_SECTIONS) and CMake only outside MSVC and Apple, so neither build stops
        linking the test there."""
        # Two links: native-core-tests', and fuzz-parsers' UBSan build of the same test.
        recipe = [line for line in self.makefile_text.splitlines() if "tests/native/test_disc_expand.c" in line]
        self.assertEqual(len(recipe), 2, "expected two Makefile lines linking test_disc_expand.c")
        for line in recipe:
            self.assertIn("$(DISC_EXPAND_WRAP_MALLOC)", line)
            self.assertNotIn("--wrap", line)
            self.assertNotIn("NK_TEST_WRAP_MALLOC", line)
        choice = _darwin_wrap_choice(self.makefile_text)
        self.assertIsNotNone(choice, "the Makefile's Darwin link-option choice is missing")
        assert choice is not None
        self.assertRegex(choice.group(1), r"(?m)^DISC_EXPAND_WRAP_MALLOC :=\s*$")
        self.assertIn("DISC_EXPAND_WRAP_MALLOC := -DNK_TEST_WRAP_MALLOC -Wl,--wrap=malloc", choice.group(2))
        guarded = re.search(r"^if\(NOT MSVC AND NOT APPLE\)\n(.*?)^endif\(\)", self.cmake_text,
                            re.MULTILINE | re.DOTALL)
        self.assertIsNotNone(guarded, "CMakeLists.txt has no if(NOT MSVC AND NOT APPLE) block")
        assert guarded is not None
        self.assertIn('target_link_options(test_disc_expand PRIVATE "-Wl,--wrap=malloc")', guarded.group(1))
        self.assertIn("target_compile_definitions(test_disc_expand PRIVATE NK_TEST_WRAP_MALLOC)", guarded.group(1))
        outside = self.cmake_text.replace(guarded.group(0), "")
        self.assertNotIn("--wrap=malloc", outside)
        # The lock-release wrap (a failed import deletes its lock file while it holds it) rides
        # on the same choice in both builds.
        self.assertIn("-DNK_TEST_WRAP_LOCK_RELEASE -Wl,--wrap=nk_platform_file_lock_release", choice.group(2))
        self.assertNotIn("nk_platform_file_lock_release", choice.group(1))
        self.assertIn('target_link_options(test_disc_expand PRIVATE "-Wl,--wrap=nk_platform_file_lock_release")',
                      guarded.group(1))
        self.assertIn("target_compile_definitions(test_disc_expand PRIVATE NK_TEST_WRAP_LOCK_RELEASE)",
                      guarded.group(1))
        self.assertNotIn("--wrap=nk_platform_file_lock_release", outside)
        # So do the flush wraps (a flush that fails fails the import).
        self.assertIn("-DNK_TEST_WRAP_SYNC -Wl,--wrap=nk_platform_sync_file -Wl,--wrap=nk_platform_sync_dir",
                      choice.group(2))
        self.assertNotIn("nk_platform_sync", choice.group(1))
        self.assertIn("target_compile_definitions(test_disc_expand PRIVATE NK_TEST_WRAP_SYNC)", guarded.group(1))
        for name in ("nk_platform_sync_file", "nk_platform_sync_dir"):
            self.assertIn(f'"-Wl,--wrap={name}"', guarded.group(1))
            self.assertNotIn(f"--wrap={name}", outside)

    def test_nk_zip_fread_wrap_is_conditional_in_both(self) -> None:
        """test_nk_zip counts the reads of its nested-header archive by wrapping fread, which
        Apple's ld64 and MSVC's linker cannot: Make adds the wrap only off a Mac
        (NK_ZIP_WRAP_FREAD, chosen beside DISC_EXPAND_WRAP_MALLOC) and CMake only outside MSVC
        and Apple; there the test prints a SKIP for the count instead of timing the open."""
        recipe = [line for line in (ROOT / "mk/native_ui_tests.mk").read_text(encoding="utf-8").splitlines()
                  if "tests/native/test_nk_zip.c" in line]
        self.assertEqual(len(recipe), 1, "expected one recipe line linking test_nk_zip.c")
        self.assertIn("$(NK_ZIP_WRAP_FREAD)", recipe[0])
        self.assertNotIn("--wrap", recipe[0])
        choice = _darwin_wrap_choice(self.makefile_text)
        self.assertIsNotNone(choice, "the Makefile's Darwin link-option choice is missing")
        assert choice is not None
        self.assertRegex(choice.group(1), r"(?m)^NK_ZIP_WRAP_FREAD :=\s*$")
        self.assertIn("NK_ZIP_WRAP_FREAD := -DNK_TEST_WRAP_FREAD -Wl,--wrap=fread", choice.group(2))
        guarded = re.search(r"^if\(NOT MSVC AND NOT APPLE\)\n((?:(?!^endif\(\)).)*?test_nk_zip.*?)^endif\(\)",
                            self.cmake_text, re.MULTILINE | re.DOTALL)
        self.assertIsNotNone(guarded, "CMakeLists.txt does not guard test_nk_zip's fread wrap")
        assert guarded is not None
        self.assertIn('target_link_options(test_nk_zip PRIVATE "-Wl,--wrap=fread")', guarded.group(1))
        self.assertIn("target_compile_definitions(test_nk_zip PRIVATE NK_TEST_WRAP_FREAD)", guarded.group(1))

    def test_package_builder_kill_wrap_is_conditional_in_both(self) -> None:
        """test_package_builder has the host refuse the terminate's SIGTERM by wrapping kill
        (#4613), which Apple's ld64 and MSVC's linker cannot: Make adds the wrap only off a Mac
        (PACKAGE_BUILDER_WRAP_KILL, chosen beside NK_ZIP_WRAP_FREAD) and CMake only outside MSVC
        and Apple; there the test prints a SKIP for that case."""
        recipe = re.search(r"^define PACKAGE_BUILDER_TEST_BIN_CMD\n(.*?)^endef",
                           (ROOT / "mk/native_ui_tests.mk").read_text(encoding="utf-8"),
                           re.MULTILINE | re.DOTALL)
        self.assertIsNotNone(recipe, "mk/native_ui_tests.mk has no PACKAGE_BUILDER_TEST_BIN_CMD")
        assert recipe is not None
        self.assertIn("$(PACKAGE_BUILDER_WRAP_KILL)", recipe.group(1))
        self.assertNotIn("--wrap", recipe.group(1))
        choice = _darwin_wrap_choice(self.makefile_text)
        self.assertIsNotNone(choice, "the Makefile's Darwin link-option choice is missing")
        assert choice is not None
        self.assertRegex(choice.group(1), r"(?m)^PACKAGE_BUILDER_WRAP_KILL :=\s*$")
        self.assertIn("PACKAGE_BUILDER_WRAP_KILL := -DNK_TEST_WRAP_KILL -Wl,--wrap=kill", choice.group(2))
        guarded = re.search(r"^if\(NOT MSVC AND NOT APPLE\)\n((?:(?!^endif\(\)).)*?test_package_builder.*?)^endif\(\)",
                            self.cmake_text, re.MULTILINE | re.DOTALL)
        self.assertIsNotNone(guarded, "CMakeLists.txt does not guard test_package_builder's kill wrap")
        assert guarded is not None
        self.assertIn('target_link_options(test_package_builder PRIVATE "-Wl,--wrap=kill")', guarded.group(1))
        self.assertIn("target_compile_definitions(test_package_builder PRIVATE NK_TEST_WRAP_KILL)",
                      guarded.group(1))
        self.assertNotIn("--wrap=kill", self.cmake_text.replace(guarded.group(0), ""))

    @staticmethod
    def _make_lines_inside_conditionals(text: str) -> set[int]:
        """The 1-based line numbers a Make conditional (ifeq/ifneq/ifdef/ifndef ... endif)
        encloses, so a link option there is host- or target-dependent. GNU Make's `else ifeq`
        replaces the branch without changing the depth."""
        depth = 0
        inside: set[int] = set()
        for number, line in enumerate(text.splitlines(), 1):
            directive = re.match(r"\s*(ifn?def|ifn?eq|else|endif)\b", line)
            if directive:
                kind = directive.group(1)
                if kind == "endif":
                    depth -= 1
                elif kind != "else":
                    depth += 1
                continue
            if depth:
                inside.add(number)
        return inside

    #: mk fragments that link only with one fixed cross linker, never the host's, keyed to that
    #: linker's driver: a --wrap there needs no host conditional, only that driver's command.
    FIXED_LINKER_FRAGMENTS = {
        "mk/lite_3ds.mk": "$(LITE_ARM)-gcc",  # devkitARM's GNU ld, the New 3DS build (#3492)
    }

    @classmethod
    def _wrap_problems(cls, relative: str, text: str) -> list[str]:
        """Each --wrap in *text* that a host whose linker lacks the option could be asked to take."""
        lines = text.splitlines()
        inside = cls._make_lines_inside_conditionals(text)
        driver = cls.FIXED_LINKER_FRAGMENTS.get(relative)
        problems = []
        for number, line in enumerate(lines, 1):
            if "--wrap" not in line.split("#", 1)[0]:
                continue
            if driver is not None:
                start = number
                while start > 1 and lines[start - 2].rstrip().endswith("\\"):
                    start -= 1
                # The command the option belongs to: the logical line up to the option, after its
                # last shell separator, so a host command chained onto the driver is not covered.
                pieces = [text.rstrip().removesuffix("\\") for text in lines[start - 1:number - 1]]
                pieces.append(line.split("--wrap", 1)[0])
                command = re.split(r";|&&|\|", " ".join(pieces))[-1]
                if not command.lstrip().startswith(driver + " "):
                    problems.append(f"{relative}:{number} passes --wrap outside a {driver} command: "
                                    f"{line.strip()}")
            elif number not in inside:
                problems.append(f"{relative}:{number} passes --wrap outside a host conditional: "
                                f"{line.strip()}")
        return problems

    def test_a_fixed_linker_fragment_keeps_its_wraps_in_its_linker_command(self) -> None:
        """mk/lite_3ds.mk links only with devkitARM's GNU ld, so its wraps need no host
        conditional, but only that linker's own command may pass one."""
        continued = " \\"  # a Make line continuation
        linked = "\n".join(("app.elf: a.o", "\t$(LITE_ARM)-gcc -specs=x.specs" + continued,
                            "\t\t-Wl,--wrap=exit" + continued, "\t\ta.o -o $@", ""))
        self.assertEqual(self._wrap_problems("mk/lite_3ds.mk", linked), [])
        for refused in (
            "app.elf: a.o\n\t$(CC) -Wl,--wrap=exit a.o -o $@\n",
            "LITE_WRAPS := -Wl,--wrap=exit\n",
            "app.elf: a.o\n\t$(LITE_ARM)-gcc a.o -o $@\n\t$(CC) -Wl,--wrap=exit a.o\n",
            "app.elf: a.o\n\t$(LITE_ARM)-gcc-ar rcs x.a -Wl,--wrap=exit\n",
            "\n".join(("app.elf: a.o", "\t$(LITE_ARM)-gcc a.o -o $@ &&" + continued,
                       "\t\t$(CC) -Wl,--wrap=exit b.o -o host", "")),
            "app.elf: a.o\n\t$(LITE_ARM)-gcc a.o -o $@; $(CC) -Wl,--wrap=exit b.o\n",
            "app.elf: a.o\n\t$(LITE_ARM)-gcc -E a.c | $(CC) -Wl,--wrap=exit -x c -\n",
        ):
            with self.subTest(text=refused):
                self.assertEqual(len(self._wrap_problems("mk/lite_3ds.mk", refused)), 1)
        # Any other fragment still needs a host conditional for the same command.
        self.assertEqual(len(self._wrap_problems("mk/selftests.mk", linked)), 1)

    def test_ge_patch_tess_malloc_wrap_is_conditional_in_the_makefile(self) -> None:
        """ge-patch-tess-selftest's failing-allocator case links with -Wl,--wrap=malloc, which
        Apple's ld64 and MSVC's linker lack: the Makefile adds it only off a Mac
        (GE_PATCH_TESS_WRAP_MALLOC, chosen beside LD_GC_SECTIONS and DISC_EXPAND_WRAP_MALLOC),
        and CMake builds no such target, so neither build stops linking the selftest there."""
        selftests = (ROOT / "mk/selftests.mk").read_text(encoding="utf-8")
        start = selftests.find("\nge-patch-tess-selftest:")
        self.assertNotEqual(start, -1, "mk/selftests.mk has no ge-patch-tess-selftest rule")
        recipe = selftests[start:selftests.find("\n\n", start)]
        self.assertIn("tests/native/ge_patch_tess_selftest.c", recipe)
        self.assertIn("$(GE_PATCH_TESS_WRAP_MALLOC)", recipe)
        self.assertNotIn("--wrap", recipe)
        self.assertNotIn("NK_TEST_WRAP_MALLOC", recipe)
        choice = _darwin_wrap_choice(self.makefile_text)
        self.assertIsNotNone(choice, "the Makefile's Darwin link-option choice is missing")
        assert choice is not None
        self.assertRegex(choice.group(1), r"(?m)^GE_PATCH_TESS_WRAP_MALLOC :=\s*$")
        self.assertIn("GE_PATCH_TESS_WRAP_MALLOC := -DNK_TEST_WRAP_MALLOC -Wl,--wrap=malloc",
                      choice.group(2))
        # Every --wrap option in the Makefile and the mk fragments sits inside a conditional, so
        # no host whose linker lacks the option is asked to take one. A fragment that links only
        # with one fixed cross linker keeps its wraps in that linker's command instead.
        for path in (ROOT / "Makefile", *sorted((ROOT / "mk").glob("*.mk"))):
            relative = path.relative_to(ROOT).as_posix()
            with self.subTest(file=relative):
                self.assertEqual(self._wrap_problems(relative, path.read_text(encoding="utf-8")), [])
        for relative in self.FIXED_LINKER_FRAGMENTS:
            with self.subTest(fixed_linker_fragment=relative):
                self.assertTrue((ROOT / relative).is_file(), f"{relative} no longer exists")
        # CMake builds no GE patch-tessellation selftest. A future target there must guard its
        # wrap like test_disc_expand's, and this test must learn to read that guard.
        self.assertNotIn("ge_patch_tess_selftest.c", self.cmake_text,
                         "CMakeLists.txt now builds the GE patch-tessellation selftest: extend this "
                         "test to require its wrap inside if(NOT MSVC AND NOT APPLE)")

    def test_core_sources_parity(self) -> None:
        """Verify identical core sources in Makefile and CMakeLists.txt."""
        expected_core = [
            "src/core/nk_shared_helpers.c",
            "src/core/nk_iso.c",
            "src/core/nk_library.c",
            "src/core/nk_launch.c",
            "src/core/nk_title_manifest.c",
            "src/core/generated/nk_title_catalog.c",
        ]
        for src in expected_core:
            self.assertIn(src, self.makefile_text, f"Missing {src} in Makefile")
            self.assertIn(src, self.cmake_text, f"Missing {src} in CMakeLists.txt")

    def test_platform_drivers_parity(self) -> None:
        """Verify Win32 and POSIX platform drivers present in both build systems."""
        expected_plat = [
            "src/core/nk_platform_win32.c",
            "src/core/nk_platform_posix.c",
        ]
        for src in expected_plat:
            self.assertIn(src, self.makefile_text, f"Missing platform driver {src} in Makefile")
            self.assertIn(src, self.cmake_text, f"Missing platform driver {src} in CMakeLists.txt")

    def test_player_sources_parity(self) -> None:
        """Make's PLAYER_SRCS and CMake's PLAYER_SOURCES name the same src/player sources, so a
        file added to one list only fails here rather than at the other system's link."""
        make_set = make_player_sources(self.makefile_text)
        self.assertEqual(make_set, cmake_player_sources(self.cmake_text),
                         "the player's src/player sources differ between make and CMake")
        expected_player = [
            "src/player/main.c",
            "src/player/player_host.c",
            "src/player/player_state.c",
            "src/player/input_settings.c",
            "src/player/iso_reader.c",
            "src/player/package_builder.c",
            "src/player/update_check.c",
            "src/player/discord_presence.c",
            "src/player/cover_art.c",
            "src/player/steam_art.c",
            "src/player/news.c",
        ]
        self.assertLessEqual(set(expected_player), make_set)

    def test_player_source_comparison_sees_a_one_sided_file(self) -> None:
        """The comparison above can fail: a source in one list only makes the sets differ."""
        mutated = re.sub(r"^(PLAYER_SRCS\s*:=)", r"\1 src/player/only_in_make.c", self.makefile_text,
                         count=1, flags=re.MULTILINE)
        self.assertNotEqual(make_player_sources(mutated), cmake_player_sources(self.cmake_text))

    def test_rcheevos_sources_parity(self) -> None:
        """Audit F-8937a7ca: Make finds the vendored rcheevos sources by wildcard and CMake lists
        them by hand. Both name every rcheevos .c file the player links, so an upstream update
        that adds or drops one fails here rather than at CMake's link."""
        make_set = make_rcheevos_sources(self.makefile_text, ROOT)
        self.assertEqual(make_set, cmake_rcheevos_sources(self.cmake_text),
                         "the rcheevos sources differ between make and CMake")
        vendored = {path.relative_to(ROOT).as_posix()
                    for path in (ROOT / RCHEEVOS_SOURCE_TREE).rglob("*.c")}
        self.assertTrue(vendored, "rcheevos is vendored")
        self.assertEqual(make_set, vendored,
                         "a vendored rcheevos source is missing from the player's build lists")

    def test_rcheevos_comparison_sees_a_one_sided_file(self) -> None:
        """The comparison above can fail: a file only one list names makes the sets differ."""
        mutated = re.sub(r"(set\(NK_RCHEEVOS_PLAYER_SOURCES\s+)",
                         r"\1third_party/rcheevos/src/only_in_cmake.c ", self.cmake_text, count=1)
        self.assertNotEqual(make_rcheevos_sources(self.makefile_text, ROOT),
                            cmake_rcheevos_sources(mutated))
        dropped = re.sub(r"\s+third_party/rcheevos/src/rc_version\.c", "", self.cmake_text,
                         count=1)
        self.assertNotEqual(make_rcheevos_sources(self.makefile_text, ROOT),
                            cmake_rcheevos_sources(dropped))

    def test_player_core_sources_are_one_set(self) -> None:
        """The player's core library is one list in both systems: make's PLAYER_CORE_SOURCES and
        CMake's CORE_SOURCES name the same files. A file the runtime also builds (such as the
        texture pack reader, #1880) appears elsewhere in both texts, so only the lists themselves
        say whether the player links it."""
        make = re.search(r"^PLAYER_CORE_SOURCES\s*:=\s*(.+)$", self.makefile_text, re.MULTILINE)
        cmake = re.search(r"^set\(CORE_SOURCES\s+(.*?)\)", self.cmake_text, re.MULTILINE | re.DOTALL)
        if make is None:
            self.fail("PLAYER_CORE_SOURCES not found in the Makefile text")
        if cmake is None:
            self.fail("set(CORE_SOURCES ...) not found in CMakeLists.txt")
        make_set = set(make.group(1).split())
        cmake_set = set(cmake.group(1).split())
        self.assertEqual(make_set, cmake_set, "the player's core sources differ between make and CMake")
        self.assertIn("src/rt/texrepl.c", make_set, "the player does not link the texture pack reader")

    def test_include_paths_parity(self) -> None:
        """The player compiles with the same repository include directories in both systems:
        the -I flags of Make's PLAYER_INCLUDES, and CMake's player include directories plus the
        PUBLIC ones of the libraries it links. A source file path that merely contains a
        directory name does not count."""
        make_set = make_player_includes(self.makefile_text)
        self.assertEqual(make_set, cmake_player_includes(self.cmake_text),
                         "the player's include directories differ between make and CMake")
        self.assertLessEqual({"src/core", "src/core/generated", "src/player"}, make_set)

    def test_include_comparison_sees_a_dropped_flag(self) -> None:
        """The comparison above can fail: dropping -Isrc/core/generated makes the sets differ."""
        mutated = re.sub(r"^(PLAYER_INCLUDES\s*:=.*?) -Isrc/core/generated\b", r"\1", self.makefile_text,
                         count=1, flags=re.MULTILINE)
        self.assertNotEqual(mutated, self.makefile_text)
        self.assertNotEqual(make_player_includes(mutated), cmake_player_includes(self.cmake_text))

    def test_library_dependencies_parity(self) -> None:
        """Verify SDL3 and platform libraries are linked in both systems."""
        self.assertIn("SDL3", self.makefile_text)
        self.assertIn("SDL3", self.cmake_text)
        self.assertIn("shell32", self.makefile_text)
        self.assertIn("shell32", self.cmake_text)
        for library in ("ole32", "uuid"):
            self.assertIn(library, self.makefile_text)
            self.assertIn(library, self.cmake_text)

    def test_update_signature_sources_and_key_parity(self) -> None:
        """Both build systems link the update signature checks into the player and its
        test, and read the two update-signing keys from the same committed files."""
        for src in (
            "src/core/nk_sig.c",
            "third_party/monocypher/monocypher.c",
            "third_party/monocypher/monocypher-ed25519.c",
        ):
            self.assertIn(src, self.makefile_text, f"Missing {src} in Makefile")
            self.assertIn(src, self.cmake_text, f"Missing {src} in CMakeLists.txt")
        for text in (self.makefile_text, self.cmake_text):
            self.assertIn("assets/update_signing_key.pub", text)
            self.assertIn("assets/update_signing_key_pq.pub", text)
            self.assertIn("NK_UPDATE_SIGNING_KEY", text)
            self.assertIn("NK_UPDATE_SIGNING_KEY_PQ", text)
            self.assertIn("NK_SIG_TEST_SIGNER", text)
        self.assertIn("test_nk_sig", self.cmake_text)
        # The TEST-ONLY signer is the tests' alone: the player links the plain library.
        player_cmake = self.cmake_text.split("add_executable(nakagawa_player", 1)[1]
        self.assertNotIn("nk_update_sig_test", player_cmake.split("add_executable(", 1)[0])
        # The Makefile passes the key to the player, the regression player and the test.
        self.assertEqual(self.makefile_text.count("$(NK_UPDATE_KEY_DEFS)"), 3)
        self.assertIn("nk_update_sig", self.cmake_text.split("add_executable(nakagawa_player", 1)[1])

    def test_update_signing_key_reader(self) -> None:
        """The Makefile's key reader takes a minisign public key file of the asked kind or
        its bare line, and prints nothing (which stops the build) for anything else; one
        key without the other stops the build too."""
        match = re.search(r'^NK_UPDATE_KEY_READER := (.*)$', self.makefile_text, re.MULTILINE)
        self.assertIsNotNone(match, "the Makefile reads the keys with one Python command")
        assert match is not None
        code = match.group(1)
        for name, kind in (("NK_UPDATE_KEY_FILE", "Ed"), ("NK_UPDATE_KEY_PQ_FILE", "SL")):
            self.assertRegex(
                self.makefile_text,
                rf'"\$\(PYTHON\)" -c "\$\(NK_UPDATE_KEY_READER\)" "\$\({name}\)" {kind}\)',
            )
        python = sys.executable
        line, comment = TEST_ONLY_MINISIGN_PUBLIC_KEY, TEST_ONLY_KEY_COMMENT
        pq_line = TEST_ONLY_MINISIGN2_PUBLIC_KEY
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "update_signing_key.pub"
            for kind, table in update_key_reader_cases():
                for content, expected in table.items():
                    with self.subTest(kind=kind, content=content):
                        path.write_bytes(content.encode("ascii"))
                        proc = subprocess.run([python, "-c", code, str(path), kind],
                                              capture_output=True, text=True, timeout=60)
                        self.assertEqual(proc.stdout.strip(), expected, proc.stderr)
            # An Ed key is not accepted as the post-quantum one.
            path.write_bytes(f"{comment}\n{line}\n".encode("ascii"))
            proc = subprocess.run([python, "-c", code, str(path), "SL"],
                                  capture_output=True, text=True, timeout=60)
            self.assertEqual(proc.stdout.strip(), "", proc.stderr)
            # A malformed committed key stops the build at parse time, even for help.
            path.write_bytes(f"{comment}\nnot a key\n".encode("ascii"))
            make = _find_gnu_make()
            if not make:
                self.skipTest("GNU Make is required for the build-stop check")
            proc = subprocess.run(
                [make, "--no-print-directory", "help", f"NK_UPDATE_KEY_FILE={path.as_posix()}",
                 f"PYTHON={Path(python).as_posix()}",
                 f"BUILD_DIR={(Path(tmp) / 'help-build').as_posix()}"],
                cwd=ROOT, capture_output=True, text=True, timeout=120,
            )
            self.assertNotEqual(proc.returncode, 0, proc.stdout)
            self.assertIn("is not a minisign public key", proc.stdout + proc.stderr)
            # A good key without its post-quantum partner stops the build as well.
            path.write_bytes(f"{comment}\n{line}\n".encode("ascii"))
            missing = Path(tmp) / "absent_pq.pub"
            proc = subprocess.run(
                [make, "--no-print-directory", "help", f"NK_UPDATE_KEY_FILE={path.as_posix()}",
                 f"NK_UPDATE_KEY_PQ_FILE={missing.as_posix()}",
                 f"PYTHON={Path(python).as_posix()}",
                 f"BUILD_DIR={(Path(tmp) / 'help-build').as_posix()}"],
                cwd=ROOT, capture_output=True, text=True, timeout=120,
            )
            self.assertNotEqual(proc.returncode, 0, proc.stdout)
            self.assertIn("committed together or not at all", proc.stdout + proc.stderr)
            # Both keys together pass the parse.
            pq_path = Path(tmp) / "update_signing_key_pq.pub"
            pq_path.write_bytes(f"{comment}\n{pq_line}\n".encode("ascii"))
            proc = subprocess.run(
                [make, "--no-print-directory", "help", f"NK_UPDATE_KEY_FILE={path.as_posix()}",
                 f"NK_UPDATE_KEY_PQ_FILE={pq_path.as_posix()}",
                 f"PYTHON={Path(python).as_posix()}",
                 f"BUILD_DIR={(Path(tmp) / 'help-build').as_posix()}"],
                cwd=ROOT, capture_output=True, text=True, timeout=120,
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_cmake_update_signing_key_reader_matches_the_makefile(self) -> None:
        """CMakeLists.txt's key reader, run in CMake script mode with the prefixes its
        own calls pass, takes the same line as the Makefile's reader from every key
        file, and stops the configure (exit 1) where the Makefile's prints nothing."""
        cmake = shutil.which("cmake")
        if not cmake:
            self.skipTest("CMake is required for the behavioural check")
        function = re.search(r"^function\(nk_read_update_key .*?^endfunction\(\)$",
                             self.cmake_text, re.MULTILINE | re.DOTALL)
        self.assertIsNotNone(function, "CMakeLists.txt reads the keys with one function")
        assert function is not None
        prefixes = {}
        for name, kind in (("NK_UPDATE_KEY_FILE", "Ed"), ("NK_UPDATE_KEY_PQ_FILE", "SL")):
            call = re.search(rf'nk_read_update_key\("\$\{{{name}\}}" "([^"]+)"', self.cmake_text)
            self.assertIsNotNone(call, f"CMakeLists.txt reads {name}")
            assert call is not None
            prefixes[kind] = call.group(1)
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "read_key.cmake"
            script.write_text(function.group(0) + "\n"
                              'nk_read_update_key("${KEY_FILE}" "${KEY_PREFIX}" key)\n'
                              'message("KEY=${key}")\n', encoding="ascii")
            path = Path(tmp) / "update_signing_key.pub"
            for kind, table in update_key_reader_cases():
                for content, expected in table.items():
                    with self.subTest(kind=kind, content=content):
                        path.write_bytes(content.encode("ascii"))
                        proc = subprocess.run(
                            [cmake, f"-DKEY_FILE={path.as_posix()}",
                             f"-DKEY_PREFIX={prefixes[kind]}", "-P", str(script)],
                            capture_output=True, text=True, timeout=60,
                        )
                        if expected:
                            self.assertEqual(proc.returncode, 0, proc.stderr)
                            self.assertIn(f"KEY={expected}", proc.stderr.splitlines())
                        else:
                            self.assertNotEqual(proc.returncode, 0, proc.stderr)
                            # CMake wraps its error text.
                            self.assertIn("is not a minisign public key of its kind",
                                          " ".join(proc.stderr.split()))

    def test_test_targets_parity(self) -> None:
        """Verify all native core test targets exist in both build systems."""
        test_targets = [
            "test_core_catalog",
            "test_parsers_hostile",
            "test_manifest_parser",
            "test_win32_process",
            "test_pgf_public",
            "test_news",
        ]
        for target in test_targets:
            # Built and run by each system, not merely named somewhere in its text.
            self.assertIn(f"-o $(BUILD_ROOT)/{target}$(EXE_EXT)", self.makefile_text,
                          f"the Makefile builds no {target}")
            self.assertIn(f"$(BUILD_ROOT_RUN)/{target}$(EXE_EXT)", self.makefile_text,
                          f"the Makefile runs no {target}")
            self.assertRegex(self.cmake_text, rf"add_executable\({target}\b",
                             f"CMakeLists.txt builds no {target}")
            self.assertRegex(self.cmake_text, rf"add_test\(NAME \S+ COMMAND {target}\b",
                             f"CMakeLists.txt runs no {target}")

    def test_package_builder_test_definitions_parity(self) -> None:
        """test_package_builder gets the same compile definitions from both builds (#3924).

        NK_PLAYER_UI_REGRESSION_TEST compiles the switch that keeps find_python_pass off the
        host's own interpreters. Without it the CMake binary found a host CPython 3.15 and its
        store-stub probe case failed, while the Makefile binary passed. Each build names its
        own scratch directory, so only SR_SELFTEST_BUILD_ROOT's value may differ.
        """
        recipe = re.search(r"^define PACKAGE_BUILDER_TEST_BIN_CMD\n(.*?)^endef",
                           (ROOT / "mk/native_ui_tests.mk").read_text(encoding="utf-8"),
                           re.MULTILINE | re.DOTALL)
        self.assertIsNotNone(recipe, "mk/native_ui_tests.mk has no PACKAGE_BUILDER_TEST_BIN_CMD")
        assert recipe is not None
        make_defs = dict(re.findall(r"(?<!\S)-D([A-Za-z_]\w*)(?:=(\S+))?", recipe.group(1)))
        block = re.search(r"^target_compile_definitions\(test_package_builder PRIVATE\n(.*?)^\)",
                          self.cmake_text, re.MULTILINE | re.DOTALL)
        self.assertIsNotNone(block, "CMakeLists.txt gives test_package_builder no compile definitions")
        assert block is not None
        cmake_defs = dict(re.findall(r"^\s*([A-Za-z_]\w*)(?:=(\S+))?\s*$", block.group(1), re.MULTILINE))
        self.assertIn("NK_PLAYER_UI_REGRESSION_TEST", make_defs)
        self.assertEqual(set(cmake_defs), set(make_defs))
        for name in set(make_defs) - {"SR_SELFTEST_BUILD_ROOT"}:
            with self.subTest(name=name):
                self.assertEqual(cmake_defs[name], make_defs[name])

    def test_public_pgf_backend_and_test_sources(self) -> None:
        """Public Make builds and both test systems compile the same reader test."""
        self.assertIn("PGF_BACKEND_SRC := src/rt/pgf_public.c", self.makefile_text)
        self.assertIn("src/rt/pgf_public.c", self.makefile_text)
        self.assertIn("src/rt/pgf_public.c", self.cmake_text)
        self.assertIn("tests/native/test_pgf_public.c", self.makefile_text)
        self.assertIn("tests/native/test_pgf_public.c", self.cmake_text)

    def test_no_file_but_the_platform_header_holds_the_application_id_or_the_installer_id(self) -> None:
        """Every build tool and program reads the identity from one place (#3498); the values themselves are
        checked in tools/test_app_identity.py."""
        installer_guid = "A37F65B8-FB5B-41BB-AC7B-3700FE43CB02"
        holders: list[str] = []
        for folder, pattern in (("src", "*.[ch]"), ("src", "*.inc"), ("tools", "*.py"), ("mk", "*.mk"),
                                ("assets/installer", "*.iss")):
            for path in sorted((ROOT / folder).rglob(pattern)):
                if path.name.startswith("test_"):
                    continue
                text = path.read_text(encoding="utf-8", errors="replace")
                if '"Nakagawa.Recomp"' in text or installer_guid in text:
                    holders.append(path.relative_to(ROOT).as_posix())
        for name in ("Makefile", "CMakeLists.txt"):
            text = (ROOT / name).read_text(encoding="utf-8", errors="replace")
            if '"Nakagawa.Recomp"' in text or installer_guid in text:
                holders.append(name)
        self.assertEqual(holders, ["src/core/nk_platform.h"])

    def test_compiler_noise_suppression_classification(self) -> None:
        """_CRT_SECURE_NO_WARNINGS is MSVC compiler noise suppression, not portable architecture:
        CMake defines it only for MSVC, and no source tests it to choose code (each use is the
        #ifndef/#define guard that silences the CRT deprecation warnings)."""
        # Architectural rule: Nakagawa uses portable abstractions (nk_platform.h),
        # not Windows-specific CRT suppressions disguised as portability.
        msvc_block = re.search(r"^if\(MSVC\)\n(.*?)^(?:else\(\)|endif\(\))", self.cmake_text,
                               re.MULTILINE | re.DOTALL)
        self.assertIsNotNone(msvc_block, "CMakeLists.txt has no top-level if(MSVC) block")
        assert msvc_block is not None
        self.assertIn("add_compile_definitions(_CRT_SECURE_NO_WARNINGS)", msvc_block.group(1))
        self.assertEqual(self.cmake_text.count("_CRT_SECURE_NO_WARNINGS"), 1,
                         "CMake must define _CRT_SECURE_NO_WARNINGS for MSVC only")
        selectors: list[str] = []
        for path in sorted((ROOT / "src").rglob("*.[ch]")):
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
            for number, line in enumerate(lines):
                if "_CRT_SECURE_NO_WARNINGS" not in line:
                    continue
                stripped = line.strip()
                if stripped.startswith("#define _CRT_SECURE_NO_WARNINGS"):
                    continue
                following = lines[number + 1].strip() if number + 1 < len(lines) else ""
                if stripped == "#ifndef _CRT_SECURE_NO_WARNINGS" and \
                        following.startswith("#define _CRT_SECURE_NO_WARNINGS"):
                    continue
                selectors.append(f"{path.relative_to(ROOT).as_posix()}:{number + 1}: {stripped}")
        self.assertEqual(selectors, [], "_CRT_SECURE_NO_WARNINGS must never select code")

    def test_verification_targets_present(self) -> None:
        """Verify make test and make check exist in Makefile (O-05)."""
        self.assertTrue(
            bool(re.search(r"^test:", self.makefile_text, re.MULTILINE)),
            "Missing test target in Makefile",
        )
        self.assertTrue(
            bool(re.search(r"^check:", self.makefile_text, re.MULTILINE)),
            "Missing check target in Makefile",
        )

    def test_public_target_catalog_covers_phony_targets(self) -> None:
        """`make help` must expose every public target exactly once (O-16)."""
        catalog = re.search(
            r"(?ms)^PUBLIC_TARGETS := \\\n(.*?)(?=^INTERNAL_TARGETS :=)",
            self.makefile_text,
        )
        self.assertIsNotNone(catalog, "Makefile must define the public target catalog")
        assert catalog is not None
        targets = re.findall(
            r"(?m)^\s*([A-Za-z0-9_.%/+?-]+)\s*\\?$",
            catalog.group(1),
        )
        self.assertEqual(len(targets), len(set(targets)), "public target catalog contains a duplicate")
        self.assertIn("help", targets)
        self.assertIn("psp-oracle", targets)
        self.assertIn("psp-oracle-nakagawa", targets)
        self.assertIn(".PHONY: $(PUBLIC_TARGETS) $(INTERNAL_TARGETS)", self.makefile_text)

        defined_targets = set(re.findall(
            r"(?m)^([A-Za-z0-9_.%/+?-]+):",
            self.makefile_text,
        ))
        # GNU make special targets are directives, not targets a user can run.
        defined_targets.difference_update({".PHONY", ".SECONDARY", ".DELETE_ON_ERROR"})
        internal = set(
            self.makefile_text.split("INTERNAL_TARGETS :=", 1)[1]
            .splitlines()[0].split()
        )
        self.assertEqual(
            defined_targets,
            set(targets) | internal,
            "public and internal target catalogs must cover every named target",
        )

        descriptions = dict(re.findall(
            r"(?m)^HELP_DESCRIPTION_([A-Za-z0-9_.%/+?-]+)\s*:=\s*(.+)$",
            self.makefile_text,
        ))
        self.assertEqual(set(targets), set(descriptions), "every public target needs one description")
        self.assertTrue(all(description.strip() for description in descriptions.values()))

    def test_provenance_refresh_wrapper_keeps_authority_explicit(self) -> None:
        self.assertRegex(self.makefile_text, r"(?m)^provenance-refresh:")
        self.assertIn("tools/provenance_refresh.py", self.makefile_text)
        self.assertIn("NK_TRUSTED_LEDGER", self.makefile_text)
        self.assertIn("PROVENANCE_REFRESH_APPLY_POLICY", self.makefile_text)

    def _readiness_dry_run(self, *assignments: str) -> list[str]:
        make = _find_gnu_make()
        if not make or not shutil.which("git"):
            self.skipTest("GNU Make and git are required for the readiness dry run")
        # Parsing writes beneath BUILD_ROOT (the SDL3 discovery fragment), so it is a scratch tree.
        build_root = tempfile.TemporaryDirectory(prefix="nk-readiness-root-")
        self.addCleanup(build_root.cleanup)
        proc = subprocess.run(
            [make, "-n", "--no-print-directory", "readiness", "NK_TRUSTED_LEDGER=unused",
             f"BUILD_ROOT={Path(build_root.name).as_posix()}",
             f"PYTHON={Path(sys.executable).as_posix()}", *assignments],
            cwd=ROOT, capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return proc.stdout.splitlines()

    def test_readiness_workdir_is_not_shared_by_sibling_checkouts(self) -> None:
        """The attestation writes and reads back policy and ledger files in its workdir, so two
        checkouts under one parent folder (worktrees <parent>/<a> and <parent>/<b>) must not
        default to one folder."""
        lines = self._readiness_dry_run()
        verify = [line for line in lines if "tools/provenance_attest_verify.py" in line]
        self.assertEqual(len(verify), 1, lines)
        match = re.search(r'--workdir "([^"]+)"', verify[0])
        self.assertIsNotNone(match, verify[0])
        assert match is not None
        workdir = Path(match.group(1)).resolve()
        self.assertEqual(workdir.parent, ROOT.parent, "the workdir stays outside the checkout")
        self.assertNotEqual(workdir.name, ".nk-readiness-verify", "shared by every sibling checkout")
        self.assertIn(ROOT.name, workdir.name, "keyed by this checkout")

    def test_readiness_control_completeness_compares_with_the_commit(self) -> None:
        """Regenerated controls staged but not committed leave HEAD without its evidence, so the
        completeness step compares the regenerated controls with HEAD, not with the index."""
        lines = self._readiness_dry_run()
        step = [line for line in lines if line.startswith('"git" diff --quiet')]
        self.assertEqual(len(step), 1, lines)
        command = step[0].split(" || ", 1)[0]
        with tempfile.TemporaryDirectory(prefix="nk-readiness-") as tmp:
            repo = Path(tmp)

            def git(*args: str) -> None:
                subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid",
                                *args], cwd=repo, check=True, capture_output=True, timeout=60)

            git("init", "-q")
            (repo / "assets").mkdir()
            controls = ("PUBLIC_EXPORT.json", "assets/public_provenance_ledger.json",
                        "assets/public_source_profile.json")
            for control in controls:
                (repo / control).write_text("{}\n", encoding="utf-8")
            git("add", *controls)
            git("commit", "-q", "-m", "base")

            def completeness() -> int:
                return subprocess.run(command, shell=True, cwd=repo, timeout=60).returncode

            self.assertEqual(completeness(), 0, "controls that match HEAD pass")
            # contrib-refresh staged the regenerated ledger; only the source change was committed.
            (repo / "assets/public_provenance_ledger.json").write_text('{"refreshed": 1}\n', encoding="utf-8")
            git("add", "assets/public_provenance_ledger.json")
            self.assertNotEqual(completeness(), 0, "a staged, uncommitted control must fail")

    def test_readiness_resolves_its_base_through_git_and_refuses_an_empty_one(self) -> None:
        """The base comes from $(GIT), not a bare `$(shell git ...)`, and an empty base stops
        readiness with a named failure instead of an argparse error from the attestation."""
        sh = shutil.which("sh")
        if not sh:
            self.skipTest("sh is required to run the readiness base check")
        lines = self._readiness_dry_run("NK_GIT_REV_HEAD=0123456789abcdef0123456789abcdef01234567",
                                        "GIT=nk-no-such-git")
        verify = [line for line in lines if "tools/provenance_attest_verify.py" in line]
        self.assertEqual(len(verify), 1, lines)
        self.assertIn('--base ""', verify[0], "the base did not come from GIT")
        step = [line for line in lines if "no merge base with origin/main" in line]
        self.assertEqual(len(step), 1, lines)
        run = subprocess.run([sh, "-c", step[0]], capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 1, run.stdout + run.stderr)
        self.assertIn("readiness: FAIL -- no merge base with origin/main", run.stdout)
        self.assertLess(lines.index(step[0]), lines.index(verify[0]))
        self.assertFalse([line for line in lines if line.startswith("git ")],
                         "a readiness step calls a bare git instead of $(GIT)")

    @staticmethod
    def _recipe(makefile: str, target: str) -> list[str]:
        """The recipe lines of ``target`` in one mk file, as written."""
        lines = (ROOT / makefile).read_text(encoding="utf-8").splitlines()
        start = lines.index(f"{target}:")
        recipe = []
        for line in lines[start + 1:]:
            if re.match(r"(ifn?def|ifn?eq|else|endif)\b", line):
                continue  # a conditional inside the recipe
            if not line.startswith("\t"):
                break
            recipe.append(line[1:])
        return recipe

    def test_readiness_and_check_run_the_modified_file_notice_audit(self) -> None:
        """AGENTS.md section 9: a publication or provenance change always runs
        tools/modified_file_notice_audit.py, so the pre-PR gates run it too."""
        audit = '"$(PYTHON)" tools/modified_file_notice_audit.py --tracked-only'
        for target in ("readiness", "check"):
            with self.subTest(target=target):
                self.assertIn(audit, self._recipe("mk/diagnostics.mk", target))
        self.assertTrue([line for line in self._readiness_dry_run()
                         if line.endswith(" tools/modified_file_notice_audit.py --tracked-only")])

    def test_japanese_font_rebuilds_when_its_converter_arguments_change(self) -> None:
        """PROJECT_JAPANESE_FONT_ARGS lives in mk/housekeeping.mk, so the hand-written nkjpn.pgf
        rule lists that file as a prerequisite, as PROJECT_FONT_RULE does for every other face."""
        text = (ROOT / "mk/housekeeping.mk").read_text(encoding="utf-8")
        rules = re.findall(r"(?m)^(\$\(PROJECT_FONT_GENERATED_DIR\)/\S+): (.*)$", text)
        prerequisites = dict(rules)
        self.assertIn("$(PROJECT_FONT_GENERATED_DIR)/nkjpn.pgf", prerequisites)
        self.assertIn("$(PROJECT_FONT_GENERATED_DIR)/$(2)", prerequisites)
        for target, line in prerequisites.items():
            with self.subTest(target=target):
                self.assertIn("mk/housekeeping.mk", line.split())

    def test_check_summary_does_not_count_a_skip_as_a_pass(self) -> None:
        """native-core-tests prints SKIP and exits 0 for a leg this host cannot run (no
        Vulkan, no SDL3_ttf), so check's last line must not report every check PASSED."""
        recipe = self._recipe("mk/diagnostics.mk", "check")
        self.assertIn("$(MAKE) native-core-tests", recipe)
        summary = recipe[-1]
        self.assertTrue(summary.startswith("@echo "), summary)
        self.assertNotIn("PASSED", summary)
        self.assertIn("SKIP", summary)
        self.assertIn("not a pass", summary)

    def test_shader_targets_cover_the_ui_shader_set(self) -> None:
        """The player links nk_ui_vk.o, which includes src/ui/shaders/ui_*.inc, so the shader
        gate compile and runtime-objects depend on checks that set as well as psp."""
        for target, verb in (("shaders", "regenerate"), ("shader-verify", "verify"),
                             ("shader-repro-verify", "verify")):
            with self.subTest(target=target):
                recipe = self._recipe("mk/fuzz_verify.mk", target)
                sets = ["ui" if "--shader-set ui" in line else "psp" for line in recipe
                        if f"tools/shader_embed.py {verb}" in line]
                self.assertEqual(sets, ["psp", "ui"], recipe)
        nk_ui_vk = (ROOT / "src/ui/backend/nk_ui_vk.c").read_text(encoding="utf-8")
        self.assertIn('"../shaders/ui_vert.inc"', nk_ui_vk)

    def test_run_starts_the_title_the_compile_goal_links(self) -> None:
        """run executes TITLE_OUTPUT (no .exe on POSIX), with ./ only for a relative path, and
        refuses an Android build, whose output is a shared library, by name."""
        make = _find_gnu_make()
        if not make:
            self.skipTest("GNU Make is required")
        ext = ".exe" if sys.platform == "win32" else ""
        with tempfile.TemporaryDirectory(prefix="nk-run-") as tmp:
            build_root = Path(tmp).resolve().as_posix()

            def dry_run(*assignments: str) -> subprocess.CompletedProcess:
                return subprocess.run(
                    [make, "-n", "-o", "all", "--no-print-directory", "run", "NK_INFO_ONLY=1",
                     "GAME_NAME=probe", f"BUILD_ROOT={build_root}",
                     f"PYTHON={Path(sys.executable).as_posix()}", *assignments],
                    cwd=ROOT, capture_output=True, text=True, timeout=120,
                )

            for build_dir, executable in ((f"{build_root}/title", f"{build_root}/title/probe{ext}"),
                                          ("build/probe", f"./build/probe/probe{ext}")):
                with self.subTest(build_dir=build_dir):
                    proc = dry_run(f"BUILD_DIR={build_dir}")
                    self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                    command = [line for line in proc.stdout.splitlines() if "--image" in line]
                    self.assertEqual(len(command), 1, proc.stdout)
                    self.assertEqual(command[0].split(" ", 1)[0], executable)
            proc = dry_run(f"BUILD_DIR={build_root}/title", "NK_TARGET=android")
            self.assertNotEqual(proc.returncode, 0, proc.stdout)
            self.assertIn("run starts a host executable", proc.stderr)
            self.assertNotIn("--image", proc.stdout)

    def test_run_names_the_folder_with_the_ui_fonts(self) -> None:
        """The launcher gives a game SR_UI_ROOT, where its in-game menu finds the fonts. Failing
        before: `make run` gave none, so a game started from a checkout had no menu."""
        make = _find_gnu_make()
        if not make:
            self.skipTest("GNU Make is required")
        show = f'"{Path(sys.executable).as_posix()}" -c "import os; print(os.environ.get(\'SR_UI_ROOT\'))"'
        with tempfile.TemporaryDirectory(prefix="nk-run-") as tmp:
            for given, wanted in ((None, ROOT.as_posix()), ("elsewhere", "elsewhere")):
                with self.subTest(given=given):
                    environment = {key: value for key, value in os.environ.items() if key != "SR_UI_ROOT"}
                    if given:
                        environment["SR_UI_ROOT"] = given
                    done = subprocess.run(
                        [make, "-s", "-o", "all", "--no-print-directory", "run", "NK_INFO_ONLY=1", "GAME_NAME=probe",
                         f"BUILD_ROOT={Path(tmp).resolve().as_posix()}", f"PYTHON={Path(sys.executable).as_posix()}",
                         f"TITLE_RUN={show}"],
                        cwd=ROOT, capture_output=True, text=True, timeout=120, env=environment)
                    self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                    self.assertEqual(os.path.normcase(done.stdout.strip().splitlines()[-1]), os.path.normcase(wanted))

    def test_a_make_without_a_goal_builds_the_game(self) -> None:
        """docs/PORTING.md step 5 names no goal. Failing before: make took the first rule it read, a
        profile stamp, wrote that one file and reported success."""
        make = _find_gnu_make()
        if not make:
            self.skipTest("GNU Make is required")
        environment = {key: value for key, value in os.environ.items() if not key.startswith("GAME_")}
        with tempfile.TemporaryDirectory(prefix="nk-default-goal-") as tmp:
            command = [make, "--no-print-directory", f"BUILD_ROOT={Path(tmp).resolve().as_posix()}",
                       f"PYTHON={Path(sys.executable).as_posix()}"]

            def run(*arguments: str) -> subprocess.CompletedProcess:
                return subprocess.run([*command, *arguments], cwd=ROOT, capture_output=True, text=True,
                                      timeout=120, env=environment)

            game = ("GAME_NAME=probe", f"GAME_ELF={Path(tmp).as_posix()}/probe.elf", "GAME_BASE=0x08804000")
            plain = run("-n", *game)
            self.assertEqual(plain.returncode, 0, plain.stderr)
            steps = [line.split()[-1] for line in plain.stdout.splitlines()
                     if re.fullmatch(r"\S*make\S* (pipeline|compile)", line)]
            self.assertEqual(steps, ["pipeline", "compile"], plain.stdout[-2000:])
            if (ROOT / "eboot.elf").exists():
                self.skipTest("this checkout has the eboot.elf that GAME_ELF names by default")
            nothing = run()
            self.assertNotEqual(nothing.returncode, 0)
            self.assertIn("name its decrypted program: GAME_ELF=<file> (docs/PORTING.md)", nothing.stderr)

    def test_the_new_3ds_build_keeps_its_own_goal(self) -> None:
        """mk/lite_3ds.mk includes the Makefile after it has named its goal, and is run without one."""
        make = _find_gnu_make()
        if not make:
            self.skipTest("GNU Make is required")
        with tempfile.TemporaryDirectory(prefix="nk-lite-goal-") as tmp:
            probe = Path(tmp) / "probe.mk"
            probe.write_text("$(info goal $(.DEFAULT_GOAL))\nprobe: ;\n", encoding="utf-8")
            for makefile, goal in (("mk/lite_3ds.mk", "lite-3ds"), ("Makefile", "all")):
                with self.subTest(makefile=makefile):
                    done = subprocess.run(
                        [make, "--no-print-directory", "-f", makefile, "-f", probe.as_posix(), "probe",
                         "NK_INFO_ONLY=1", f"BUILD_ROOT={Path(tmp).as_posix()}",
                         f"PYTHON={Path(sys.executable).as_posix()}"],
                        cwd=ROOT, capture_output=True, text=True, timeout=120)
                    self.assertIn(f"goal {goal}", done.stdout.splitlines(), done.stderr[-2000:])

    def test_audited_public_controls_stay_diff_visible(self) -> None:
        """The provenance controls are audited bytes, so PR diffs must show them.

        GitHub collapses diffs of paths marked ``linguist-generated``; marking the
        ledger or export that way would hide exactly the bytes a reviewer must see.
        """
        attributes = (ROOT / ".gitattributes").read_text(encoding="utf-8")
        for path in (
            "/PUBLIC_EXPORT.json",
            "/assets/public_provenance_ledger.json",
            "/assets/public_source_profile.json",
        ):
            with self.subTest(path=path):
                self.assertNotRegex(
                    attributes,
                    rf"(?m)^{re.escape(path)}\s+.*linguist-generated",
                )

    def test_help_skips_parse_time_side_effects(self) -> None:
        """`make help` must not create or invalidate profile stamps or build dirs."""
        self.assertRegex(self.makefile_text, r"(?m)^NK_INFO_ONLY_GOALS := help$")
        self.assertIn(
            "ifeq ($(strip $(filter clean distclean,$(MAKECMDGOALS))$(NK_INFO_ONLY)),)",
            self.makefile_text,
        )
        make = _find_gnu_make()
        if not make:
            self.skipTest("GNU Make is required for the behavioural check")
        with tempfile.TemporaryDirectory() as tmp:
            build_root = Path(tmp) / "help-build"
            build_dir = build_root / "probe"
            command = [make, "--no-print-directory", f"BUILD_ROOT={build_root.as_posix()}",
                       f"BUILD_DIR={build_dir.as_posix()}",
                       f"PYTHON={Path(sys.executable).as_posix()}"]
            proc = subprocess.run(
                [*command, "help"],
                cwd=ROOT, capture_output=True, text=True, timeout=120,
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("help - list every public Make target", proc.stdout)
            # Make can report success even when a parse-time shell command failed.
            self.assertNotIn("build_profile:", proc.stderr)
            self.assertFalse(
                build_root.exists(),
                "make help created build state: "
                + ", ".join(sorted(p.name for p in build_root.rglob("*"))),
            )

            # Even in a dry run, Make remakes included profile stamps for a build.
            mixed = subprocess.run(
                [*command, "-n", "help", "portable-core-objects"],
                cwd=ROOT, capture_output=True, text=True, timeout=120,
            )
            self.assertEqual(mixed.returncode, 0, mixed.stdout + mixed.stderr)
            names = "\n".join(p.name for p in build_dir.iterdir())
            for profile in ("codegen", "runtime", "recomp"):
                self.assertRegex(names, rf"(?m)^\.{profile}-profile-[0-9a-f]{{20}}$")


_RULE_LINE = re.compile(r"^([A-Za-z0-9_.-]+(?:[ \t]+[A-Za-z0-9_.-]+)*)[ \t]*:(?![:=])[ \t]*(.*)$")


def _make_prerequisites(makefile_text: str) -> dict[str, set[str]]:
    """Each literally named Make target's literally named prerequisites, over every rule line."""
    prerequisites: dict[str, set[str]] = {}
    for line in makefile_text.splitlines():
        match = _RULE_LINE.match(line)
        if match is None:
            continue
        for target in match.group(1).split():
            prerequisites.setdefault(target, set()).update(match.group(2).split(";", 1)[0].split())
    return prerequisites


def _reachable(prerequisites: dict[str, set[str]], roots: set[str]) -> set[str]:
    seen = set(roots)
    pending = list(roots)
    while pending:
        for prerequisite in prerequisites.get(pending.pop(), ()):
            if prerequisite not in seen:
                seen.add(prerequisite)
                pending.append(prerequisite)
    return seen


class HostNeutralSelftestWiringTests(unittest.TestCase):
    """A selftest that needs nothing but a C compiler runs in a hosted gate.

    Failing-before (audit 2026-11-17 F-803b2d02): dispatch-selftest, stale-code-selftest and
    asset-index-selftest are host-neutral, and .github/REVIEW.md names dispatch-selftest in the
    runtime ladder and asks that new selftests be wired into a hosted target such as
    native-core-tests, yet no aggregate and no workflow ran any of the three targets.
    """

    def setUp(self) -> None:
        self.makefile_text = read_makefile(ROOT)
        self.prerequisites = _make_prerequisites(self.makefile_text)
        workflows = "\n".join(path.read_text(encoding="utf-8")
                              for path in sorted((ROOT / ".github" / "workflows").glob("*.y*ml")))
        named = {target for target in self.prerequisites
                 if re.search(rf"(?<![\w-]){re.escape(target)}(?![\w-])", workflows)}
        self.native_core = _reachable(self.prerequisites, {"native-core-tests"})
        self.hosted = _reachable(self.prerequisites, named) | self.native_core

    def _host_neutral_selftests(self) -> list[str]:
        """Each `*-selftest` rule whose own comment block calls it host-neutral."""
        lines = self.makefile_text.splitlines()
        found = []
        for index, line in enumerate(lines):
            match = re.match(r"^([a-z0-9-]+-selftest):", line)
            if match is None:
                continue
            comment: list[str] = []
            above = index - 1
            while above >= 0 and lines[above].startswith("#"):
                comment.insert(0, lines[above])
                above -= 1
            if comment and re.match(rf"#\s*{re.escape(match.group(1))}\b", comment[0]) \
                    and "host-neutral" in " ".join(comment):
                found.append(match.group(1))
        return found

    def test_every_host_neutral_selftest_runs_under_native_core_tests(self) -> None:
        targets = self._host_neutral_selftests()
        for target in ("dispatch-selftest", "stale-code-selftest", "asset-index-selftest"):
            self.assertIn(target, targets, f"{target} no longer says it is host-neutral")
        for target in targets:
            with self.subTest(target=target):
                self.assertTrue(target in self.native_core, f"{target} is host-neutral but native-core-tests skips it")

    def test_every_selftest_the_review_ladder_names_runs_in_a_hosted_gate(self) -> None:
        review = (ROOT / ".github" / "REVIEW.md").read_text(encoding="utf-8")
        ladder = re.search(r"(?ms)^- Runtime: (.*?)(?=^- )", review)
        self.assertIsNotNone(ladder, ".github/REVIEW.md has no runtime ladder")
        assert ladder is not None
        named = re.findall(r"`([a-z0-9-]+)`", ladder.group(1))
        selftests = [name for name in named if name.endswith(("selftest", "-mutants"))]
        self.assertIn("dispatch-selftest", selftests)
        for target in selftests:
            with self.subTest(target=target):
                self.assertTrue(target in self.prerequisites, f"REVIEW.md names a target that does not exist: {target}")
                self.assertTrue(target in self.hosted, f"REVIEW.md names {target}, which no hosted gate runs")


_COUNT_WORDS = {"two": 2, "three": 3, "four": 4, "five": 5, "six": 6, "seven": 7, "eight": 8,
                "nine": 9, "ten": 10, "eleven": 11, "twelve": 12, "thirteen": 13, "fourteen": 14,
                "fifteen": 15, "sixteen": 16, "seventeen": 17, "eighteen": 18, "nineteen": 19,
                "twenty": 20, "thirty": 30}


def _help_counts(description: str) -> list[int]:
    """The variant counts a ``make help`` line states: ``fourteen broken``, ``14 broken``, ``builds
    thirteen binaries``, ``twenty-eight broken`` (28, not the ``eight`` inside it).  A word before
    ``binaries`` that is not a count (``linked binaries``) is no count.  A word before ``broken`` is
    always a count, and a hyphenated word only part of which is a count word (``ninety-four``)
    always one too, so either raises when this table cannot read it: a count this table cannot read
    never passes unchecked (review of #3706: ``kills forty broken`` and ``13 broken`` were skipped)."""
    counts = []
    for phrase, noun in re.findall(r"(?<![\w-])(\d+|[a-z]+(?:-[a-z]+)*) (broken|binaries)\b", description):
        if phrase.isdigit():
            counts.append(int(phrase))
            continue
        parts = phrase.split("-")
        known = [part in _COUNT_WORDS for part in parts]
        if not any(known) and noun == "binaries":
            continue
        if not all(known):
            raise ValueError(f"cannot read the count {phrase!r}; add its words to _COUNT_WORDS")
        counts.append(sum(_COUNT_WORDS[part] for part in parts))
    return counts


#: The mutant targets whose ``make help`` line states how many broken variants they kill.
_COUNTED_MUTANT_TARGETS = frozenset({
    "ge-vertex-cache-mutants", "ge-list-window-mutants", "ge-aa-line-mutants", "ge-specular-skip-mutants",
    "gpu-coherence-selftest-snapbar-mutants", "gpu-coherence-twin-mutants", "gpu-dst-read-mutants",
    "gpu-stencil-once-mutants", "gpu-logic-op-mutants", "gpu-line-mutants", "gpu-mips-mutant", "gpu-special-mutants",
})


def _recipe_variant_count(makefile: str, target: str) -> int | None:
    """How many variants the ``for m in ...; do`` list of *target*'s recipe runs, or None when the
    makefile has no recipe for *target* or the recipe has no such list."""
    start = re.search(rf"(?m)^{re.escape(target)}:", makefile)
    if start is None:
        return None
    end = makefile.find("\n\n", start.start())
    recipe = makefile[start.start():end if end != -1 else len(makefile)]
    loop = re.search(r"for [mn] in ((?:[^;\\]|\\\n)+); do", recipe)
    return None if loop is None else len(loop.group(1).replace("\\", " ").split())


class GpuCoherenceMutantWiringTests(unittest.TestCase):
    """gpu-coherence-selftest runs every mutant target docs/CI.md says follows it (#3328).

    Failing-before (review of #3310): dropping gpu-line-mutants or gpu-logic-op-mutants from the
    recipe survived every unit test, since the catalog check only asks that each target exists.
    """

    def _recipe_make_targets(self) -> list[str]:
        """The targets the gpu-coherence-selftest recipe runs through a recursive $(MAKE)."""
        lines = (ROOT / "mk/selftests.mk").read_text(encoding="utf-8").splitlines()
        starts = [index for index, line in enumerate(lines) if line.startswith("gpu-coherence-selftest:")]
        if len(starts) != 1:
            raise AssertionError(f"mk/selftests.mk has {len(starts)} gpu-coherence-selftest rules, not one")
        targets = []
        for line in lines[starts[0] + 1:]:
            if not line.startswith("\t"):
                break
            match = re.match(r"\t@?\$\(MAKE\)(?:\s+-\S+)*\s+([a-z0-9-]+)", line)
            if match is not None:
                self.assertNotIn("||", line, f"gpu-coherence-selftest must propagate failures: {line.strip()}")
                targets.append(match.group(1))
        return targets

    @staticmethod
    def _documented_mutant_targets() -> tuple[int, list[str]]:
        """The count and the names in docs/CI.md's "N mutant targets follow" passage."""
        text = (ROOT / "docs/CI.md").read_text(encoding="utf-8")
        match = re.search(r"(?s)\b([A-Za-z]+)\s+mutant\s+targets\s+follow\b(.*?)"
                          r"\sA\s+mutant\s+target\s+that\s+gets\s+exit\s+77", text)
        if match is None:
            raise AssertionError('docs/CI.md has no "<count> mutant targets follow" passage for gpu-coherence-selftest')
        word = match.group(1).lower()
        if word not in _COUNT_WORDS:
            raise AssertionError(f'docs/CI.md counts the mutant targets as "{match.group(1)}", not a number word')
        names = re.findall(r"`([a-z0-9-]+-mutants?)`", match.group(2))
        return _COUNT_WORDS[word], names

    def test_recipe_runs_every_mutant_target_ci_md_lists(self) -> None:
        count, documented = self._documented_mutant_targets()
        run = [target for target in self._recipe_make_targets() if target.endswith(("-mutant", "-mutants"))]
        self.assertEqual(len(documented), len(set(documented)), f"docs/CI.md names a mutant target twice: {documented}")
        self.assertEqual(len(documented), count,
                         f"docs/CI.md says {count} mutant targets follow but names {len(documented)}: {documented}")
        for target in documented:
            with self.subTest(target=target):
                self.assertIn(target, run, f"docs/CI.md lists {target}, which gpu-coherence-selftest does not run")
        for target in run:
            with self.subTest(target=target):
                self.assertIn(target, documented, f"gpu-coherence-selftest runs {target}, which docs/CI.md does not list")
        self.assertEqual(len(run), len(set(run)), f"gpu-coherence-selftest runs a mutant target twice: {run}")

    def test_make_help_counts_match_the_variants_each_mutant_recipe_runs(self) -> None:
        """``make help`` says how many broken variants a mutant target kills; the recipe's
        ``for m in ...`` list is the number it runs (#3602: the lines target said twelve, ran 14)."""
        makefile = (ROOT / "mk/selftests.mk").read_text(encoding="utf-8")
        public = (ROOT / "mk/public_targets.mk").read_text(encoding="utf-8")
        checked = []
        for target, description in re.findall(r"(?m)^HELP_DESCRIPTION_(\S+) := (.+)$", public):
            said = _help_counts(description)
            if not said:
                continue
            with self.subTest(target=target):
                variants = _recipe_variant_count(makefile, target)
                self.assertIsNotNone(
                    variants, f"make help counts {target}'s variants, but mk/selftests.mk has no recipe for "
                    "it with a `for m in ...; do` variant list")
                for count in said:
                    self.assertEqual(
                        count, variants, f"make help says {target} runs {count} variants; its recipe runs {variants}")
                checked.append(target)
        # A count dropped from, or reworded out of, one of these lines would take its target out of
        # the check above without a failure (review of #3706).
        self.assertLessEqual(_COUNTED_MUTANT_TARGETS, set(checked),
                             "make help no longer states a count this check reads for these targets")

    def test_make_help_reports_both_ge_line_and_specular_mutant_counts(self) -> None:
        """The public help must retain the line and specular counts when their table rows merge."""
        make = _find_gnu_make()
        if not make:
            self.skipTest("GNU Make is required to read public help")
        proc = subprocess.run(
            [make, "--no-print-directory", "help", f"PYTHON={Path(sys.executable).as_posix()}"],
            cwd=ROOT, capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        recipes = (ROOT / "mk/selftests.mk").read_text(encoding="utf-8")
        help_entries = re.findall(r"(?m)^[ \t]*(\S+) - (.*)$", proc.stdout)
        for target in ("ge-aa-line-mutants", "ge-specular-skip-mutants"):
            with self.subTest(target=target):
                descriptions = [description for name, description in help_entries if name == target]
                self.assertEqual(len(descriptions), 1, f"make help must list {target} once")
                variants = _recipe_variant_count(recipes, target)
                self.assertIsNotNone(variants, f"{target} needs a mutant loop")
                self.assertEqual(
                    _help_counts(descriptions[0]), [variants], f"make help count for {target} differs from its recipe"
                )

    def test_help_counts_read_whole_count_words(self) -> None:
        """A hyphenated count is the whole number, not its last word (review of #3706: ``twenty-eight
        broken`` read as eight), and a count this table cannot read fails instead of passing."""
        self.assertEqual(_help_counts("kills fourteen broken variants (builds fourteen binaries)"), [14, 14])
        self.assertEqual(_help_counts("kills twenty-eight broken variants"), [28])
        self.assertEqual(_help_counts("kills 13 broken textured-line variants"), [13])
        with self.assertRaisesRegex(ValueError, "'forty'"):
            _help_counts("kills forty broken variants")
        with self.assertRaisesRegex(ValueError, "'kills'"):
            _help_counts("kills broken textured-line variants")
        self.assertEqual(_help_counts("remove intermediates while preserving linked binaries"), [])
        with self.assertRaisesRegex(ValueError, "ninety-four"):
            _help_counts("kills ninety-four broken variants")

    def test_recipe_variant_count_names_a_missing_recipe(self) -> None:
        """A counted target with no recipe is None (a named failure above), not a bare ``str.index`` error."""
        continued = "\\" + "\n"  # a backslash continuation, as the twin target's list has
        makefile = f"a-mutants:\n\t@for m in 1 2 {continued}\t\t3; do echo $$m; done\n\nb-mutants:\n\t@echo none\n"
        self.assertEqual(_recipe_variant_count(makefile, "a-mutants"), 3)
        self.assertIsNone(_recipe_variant_count(makefile, "b-mutants"))
        self.assertIsNone(_recipe_variant_count(makefile, "c-mutants"))


# The gpu-coherence mutant families that build one binary per mutant, each with the macro it switches on.
_GPU_MUTANT_FAMILIES = {
    "gpu-coherence-selftest-snapbar-mutants": "SR_GPU_SNAPBAR_MUTANT",
    "gpu-dst-read-mutants": "SR_GPU_DSTREAD_MUTANT",
    "gpu-stencil-once-mutants": "SR_GPU_STENCIL_ONCE_MUTANT",
    "gpu-logic-op-mutants": "SR_GPU_LOGIC_MUTANT",
    "gpu-line-mutants": "SR_GPU_LINE_MUTANT",
}

# A stand-in for gcc: logs each call, one line of arguments, and creates the file it names with -o.
_LOGGING_CC = (
    '#!/bin/sh\nprintf "%s\\n" "$*" >> "$NK_TEST_CC_LOG"\nout=\n'
    'while [ "$#" -gt 0 ]; do if [ "$1" = -o ]; then out="$2"; fi; shift; done\n'
    '[ -z "$out" ] || : > "$out"\n'
)
# Windows' own sort.exe, which a default Git for Windows PATH finds before the POSIX one: it ends each
# line with CRLF. The recipe must not depend on which sort it finds.
_CRLF_SORT = '#!/bin/sh\nwhile IFS= read -r line; do printf "%s\\r\\n" "$line"; done\n'


class GpuMutantSharedObjectTests(unittest.TestCase):
    """A gpu-coherence mutant family compiles the binary's unchanged sources once, not per mutant.

    Every family's macro is read by src/rt/gpu_sdl3vk/ge_gpu.c alone, yet each of the 44 mutants
    compiled every source of the selftest again, about half of each build. The family's recipe, as
    make prints it, runs here against a logging compiler.
    """

    TU = "src/rt/gpu_sdl3vk/ge_gpu.c"
    make: ClassVar[str | None]
    shell: ClassVar[str | None]

    @classmethod
    def setUpClass(cls) -> None:
        cls.make = _find_gnu_make()
        cls.shell = shutil.which("sh")

    def setUp(self) -> None:
        if not self.make or not self.shell:
            self.skipTest("GNU Make and a POSIX sh are required to print and run the recipe")
        holder = tempfile.TemporaryDirectory(prefix="nk-gpu-mutant-objects-")
        self.addCleanup(holder.cleanup)
        self.scratch = Path(holder.name)
        self.build_root = (self.scratch / "build").as_posix()
        self.build_dir = f"{self.build_root}/gpu"

    def _printed(self, *goals: str) -> str:
        assert self.make is not None
        done = subprocess.run(
            [self.make, "-n", "-B", "--no-print-directory", "CC=gcc", f"BUILD_ROOT={self.build_root}",
             f"BUILD_DIR={self.build_dir}", f"PYTHON={Path(sys.executable).as_posix()}", *goals],
            cwd=ROOT, capture_output=True, text=True, timeout=300,
        )
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        return done.stdout

    def _bin_command(self) -> tuple[list[str], list[str]]:
        """GPU_COHERENCE_BIN's own rule: the flags before its -o, and what it links, in its order."""
        binary = f"{self.build_dir}/gpu_coherence_selftest.exe"
        text = self._printed(binary).replace("\\\n", " ")
        command = next(line for line in text.splitlines() if f"-o {binary} " in line)
        flags, inputs = command.split(f"-o {binary} ", 1)
        return flags.split(), [word for word in inputs.split() if word.endswith((".c", ".o"))]

    def _run(self, functions: str, script: str,
             cwd: Path = ROOT) -> tuple[subprocess.CompletedProcess[str], list[list[str]]]:
        assert self.shell is not None
        stubs = self.scratch / "bin"
        stubs.mkdir(exist_ok=True)
        for name, body in (("gcc", _LOGGING_CC), ("sort", _CRLF_SORT)):
            (stubs / name).write_text(body, encoding="utf-8", newline="\n")
            (stubs / name).chmod(0o755)
        log = self.scratch / "cc.log"
        log.write_text("", encoding="utf-8")
        env = {**os.environ, "PATH": f"{stubs}{os.pathsep}{os.environ.get('PATH', '')}",
               "NK_TEST_CC_LOG": str(log)}
        done = subprocess.run([self.shell, "-c", f"{functions}\n{script}"], cwd=cwd, env=env,
                              capture_output=True, text=True, timeout=120)
        return done, [line.split() for line in log.read_text(encoding="utf-8").splitlines()]

    def _functions(self, family: str) -> str:
        """The recipe's shell functions, as make passes them to the shell."""
        recipe = self._printed(family)
        self.assertIn("nk_mutant_object() {", recipe, f"{family} builds no mutant from shared objects")
        start = recipe.index("nk_mutant_object() {")
        return recipe[start:recipe.index("nk_objdir=", start)]

    def test_each_family_names_its_own_macro_to_both_steps(self) -> None:
        makefile = (ROOT / "mk" / "selftests.mk").read_text(encoding="utf-8")
        for family, macro in _GPU_MUTANT_FAMILIES.items():
            with self.subTest(family=family):
                start = makefile.index(f"\n{family}: ")
                recipe = makefile[start:makefile.index("\n\n", start)]
                self.assertEqual(re.findall(r"nk_mutant_objects (\S+) ", recipe), [macro])
                self.assertEqual(re.findall(r'nk_mutant_link "\$\$bin" "\$\$nk_objdir" (\w+)=', recipe), [macro])
                self.assertNotIn("$(GEGPU_SRCS)", recipe, f"{family} still compiles every source per mutant")
                self.assertLess(recipe.index("nk_mutant_objects "), recipe.index("for m in "))

    def test_a_family_compiles_the_other_sources_once_and_the_mutant_file_per_mutant(self) -> None:
        bin_flags, inputs = self._bin_command()
        self.assertIn(self.TU, inputs)
        for flag in ("-ffunction-sections", "-fdata-sections"):
            self.assertIn(flag, bin_flags)
        gc_sections = [flag for flag in bin_flags if flag.endswith(("--gc-sections", "-dead_strip"))]
        self.assertEqual(len(gc_sections), 1, bin_flags)
        sources = [word for word in inputs if word.endswith(".c") and word != self.TU]
        objdir = (self.scratch / "family_mutant_objects").as_posix()
        binaries = [(self.scratch / f"family_mutant{m}.exe").as_posix() for m in (1, 2)]
        done, calls = self._run(
            self._functions("gpu-stencil-once-mutants"),
            f'nk_mutant_objects SR_GPU_STENCIL_ONCE_MUTANT "{objdir}" || exit 1\n'
            + "".join(f'nk_mutant_link "{binary}" "{objdir}" SR_GPU_STENCIL_ONCE_MUTANT={m} || exit 1\n'
                      for m, binary in zip((1, 2), binaries, strict=True)),
        )
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        compiles = [call for call in calls if "-c" in call]
        compiled = [call[call.index("-c") + 1] for call in compiles]
        self.assertEqual(compiled, sources + [self.TU, self.TU])
        for call in compiles:
            for flag in ("-DSR_GPU_COHERENCE_SELFTEST", "-ffunction-sections", "-fdata-sections"):
                self.assertIn(flag, call, "a mutant compiles with GPU_COHERENCE_BIN's flags")
        for call in compiles[:len(sources)]:
            self.assertFalse(any("MUTANT" in word for word in call), call)
            self.assertTrue(call[call.index("-o") + 1].startswith(objdir + "/"), call)
        for m, (call, binary) in enumerate(zip(compiles[len(sources):], binaries, strict=True), start=1):
            self.assertIn(f"-DSR_GPU_STENCIL_ONCE_MUTANT={m}", call)
            self.assertEqual(call[call.index("-o") + 1], f"{binary}.o")
        links = [call for call in calls if "-c" not in call]
        self.assertEqual(len(links), 2, links)
        for link, binary in zip(links, binaries, strict=True):
            self.assertEqual(link[link.index("-o") + 1], binary)
            self.assertIn(gc_sections[0], link, "a mutant links with GPU_COHERENCE_BIN's flags")
            linked = [word for word in link if word.endswith(".o")]
            objects = {source: f"{objdir}/{source.replace('/', '_')}.o" for source in sources}
            expected = [f"{binary}.o" if word == self.TU else objects.get(word, word) for word in inputs]
            self.assertEqual(linked, expected, "a mutant links what GPU_COHERENCE_BIN links, in its order")

    def test_a_macro_another_file_reads_is_refused_before_anything_compiles(self) -> None:
        """The selftest itself reads SR_GPU_MIPS_SELFTEST: shared objects would build it without."""
        objdir = (self.scratch / "refused_mutant_objects").as_posix()
        done, calls = self._run(self._functions("gpu-line-mutants"),
                                f'nk_mutant_objects SR_GPU_MIPS_SELFTEST "{objdir}"')
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("SR_GPU_MIPS_SELFTEST is named in ", done.stderr)
        for reader in (self.TU, "tests/native/gpu_coherence_selftest.c"):
            self.assertIn(f" {reader} ", done.stderr)
        self.assertIn(f"and not in {self.TU} alone", done.stderr)
        self.assertEqual(calls, [])
        self.assertFalse(Path(objdir).exists())

    def test_a_header_inc_or_third_party_reader_is_refused(self) -> None:
        """A shared source also compiles the headers, .inc files and third_party sources it reads."""
        functions = self._functions("gpu-line-mutants")
        for number, reader in enumerate(("", "src/rt/gpu_sdl3vk/ge_gpu.h", "src/rt/gpu_sdl3vk/sdl3vk_selftest.inc",
                                         "third_party/xbrz/xbrz.c")):
            with self.subTest(reader=reader or "the mutant file alone"):
                tree = self.scratch / f"tree{number}"
                for directory in ("src/rt/gpu_sdl3vk", "tests/native", "third_party/xbrz"):
                    (tree / directory).mkdir(parents=True, exist_ok=True)
                for path in (self.TU, reader):
                    if path:
                        (tree / path).write_text("#ifdef SR_GPU_LINE_MUTANT\n#endif\n", encoding="utf-8")
                objdir = (tree / "line_mutant_objects").as_posix()
                done, calls = self._run(functions, f'nk_mutant_objects SR_GPU_LINE_MUTANT "{objdir}"', cwd=tree)
                if not reader:
                    self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                    self.assertTrue(calls)
                    continue
                self.assertNotEqual(done.returncode, 0)
                self.assertIn(reader, done.stderr)
                self.assertIn(f"and not in {self.TU} alone", done.stderr)
                self.assertEqual(calls, [])
                self.assertFalse(Path(objdir).exists())


class SdlBootstrapWarningScopeTests(unittest.TestCase):
    """NK_BOOTSTRAP_SDL3 builds SDL3 with SDL's own warnings, not the project's -Werror (#3614).

    Runs CMakeLists.txt's own warning block and SDL3 bootstrap block in a scratch project, with
    FETCHCONTENT_SOURCE_DIR_SDL3 pointing at a stand-in SDL source, so nothing is downloaded.
    The stand-in, and a project target declared after the bootstrap, each compile a signed and
    unsigned comparison: GCC 13 refused SDL's own k_rem_pio2.c for the same -Wsign-compare.
    """

    WARNING = "int nk_compare(int a, unsigned b) { return a < b; }\n"

    @staticmethod
    def _block(cmake_text: str, opener: str, indent: str) -> str:
        start = cmake_text.index(opener)
        end = cmake_text.index(f"\n{indent}endif()", start) + len(f"\n{indent}endif()")
        return cmake_text[start:end]

    def _harness(self, root: Path) -> Path:
        cmake_text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        warnings = self._block(cmake_text, "if(MSVC)\n", "")
        bootstrap = self._block(cmake_text, "    if(NOT SDL3_FOUND AND NK_BOOTSTRAP_SDL3)", "    ")
        self.assertIn("-Werror", warnings)
        self.assertIn("FetchContent_MakeAvailable(SDL3)", bootstrap)
        sdl = root / "sdl"
        sdl.mkdir()
        (sdl / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\nproject(SDL3 LANGUAGES C)\n"
            "add_library(sdl_stand_in STATIC k_rem_pio2.c)\n", encoding="utf-8")
        (sdl / "k_rem_pio2.c").write_text(self.WARNING, encoding="utf-8")
        project = root / "project"
        project.mkdir()
        (project / "after.c").write_text(self.WARNING, encoding="utf-8")
        (project / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\nproject(nk_bootstrap_harness LANGUAGES C)\n"
            f"{warnings}\noption(NK_BOOTSTRAP_SDL3 \"\" ON)\n{bootstrap}\n"
            "add_library(nk_after STATIC after.c)\n", encoding="utf-8")
        build = root / "build"
        configured = subprocess.run(
            ["cmake", "-S", str(project), "-B", str(build), "-DNK_BOOTSTRAP_SDL3=ON",
             f"-DFETCHCONTENT_SOURCE_DIR_SDL3={sdl}", "-DFETCHCONTENT_FULLY_DISCONNECTED=ON"],
            capture_output=True, text=True, timeout=300, check=False)
        self.assertEqual(configured.returncode, 0, configured.stdout + configured.stderr)
        return build

    def _build(self, build: Path, target: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(["cmake", "--build", str(build), "--target", target],
                              capture_output=True, text=True, timeout=300, check=False)

    @unittest.skipIf(os.name == "nt", "the stand-in warning is the GCC and Clang -Wsign-compare one")
    @unittest.skipUnless(shutil.which("cmake"), "cmake is not installed")
    def test_the_bootstrapped_sdl_builds_without_the_projects_werror(self):
        with tempfile.TemporaryDirectory(prefix="nk-sdl-bootstrap-") as temporary:
            build = self._harness(Path(temporary))
            sdl = self._build(build, "sdl_stand_in")
            self.assertEqual(sdl.returncode, 0,
                             "the project's -Werror reached the bootstrapped SDL3:\n"
                             + sdl.stdout + sdl.stderr)
            # The project's own targets declared after the bootstrap still build with -Werror.
            after = self._build(build, "nk_after")
            self.assertNotEqual(after.returncode, 0, after.stdout + after.stderr)
            self.assertIn("sign-compare", after.stdout + after.stderr)


if __name__ == "__main__":
    unittest.main()
