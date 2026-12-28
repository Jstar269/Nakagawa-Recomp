# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Coverage contract for ``native-core-tests`` (#735 items 3 and 7).

The target shares compiled core objects and expands its test-binary recipes as macros. These
checks read the target's dry run, which lists every command Make would execute, so they hold
without building anything: every test binary the dry run shows being linked is run after its
link, every binary run on its own line is linked, and the core sources compile once per flag
set. A recipe that names its binary through a shell variable is not seen.

``SanitizerLivenessTests`` is the one part that compiles: hosted CI runs it before its sanitizer
builds to show that their sanitizers end a broken program (#2575).
"""

from __future__ import annotations

import os
import re
import shlex
import shutil
import signal
import subprocess
import tempfile
import unittest
from unittest import mock
from pathlib import Path
import sys
from typing import NoReturn

sys.path.insert(0, str(Path(__file__).resolve().parent))
from makefile_text import read_makefile, selftest_object_rules  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]

# Every dry run names a scratch BUILD_ROOT: parsing the Makefile writes beneath BUILD_ROOT (the
# SDL3 discovery fragment, a named title's stamps), so the checkout's build/ is never touched.
# Commands are compared after that root is folded back to the literal `build/` spelling.
_SCRATCH_ROOT = tempfile.TemporaryDirectory(prefix="nk-native-core-dry-")
unittest.addModuleCleanup(_SCRATCH_ROOT.cleanup)
_SCRATCH = Path(_SCRATCH_ROOT.name).as_posix()


# Linked to prove a link, never run: the Ace UI selftest's first build shows that the UI pass,
# the keyboard model and nk_ui link without the rest of the renderer (mk/native_ui_tests.mk).
_LINK_ONLY = frozenset({"ace_ui_selftest_s1"})


def _make_program() -> str | None:
    for name in ("mingw32-make", "make"):
        found = shutil.which(name)
        if found:
            return found
    return None


def _commands(lines: list[str]) -> list[str]:
    """Join backslash-continued lines so each entry is one shell command."""
    commands: list[str] = []
    pending = ""
    for line in lines:
        stripped = line.strip()
        if stripped.endswith("\\"):
            pending += stripped[:-1] + " "
            continue
        commands.append((pending + stripped).strip())
        pending = ""
    if pending.strip():
        commands.append(pending.strip())
    return commands


def _dry_run(*goals: str) -> list[str]:
    make = _make_program()
    if make is None:
        raise unittest.SkipTest("no make program on PATH")
    result = subprocess.run(
        [make, "--no-print-directory", "-n", "CC=gcc", f"BUILD_ROOT={_SCRATCH}", *goals],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        raise AssertionError(f"make -n {' '.join(goals)} failed:\n{result.stderr}")
    return [_fold_root(c) for c in _commands(result.stdout.splitlines())]


def _fold_root(command: str) -> str:
    """Spell the scratch BUILD_ROOT as `build` so expectations read like the default layout."""
    return command.replace(_SCRATCH + "/", "build/").replace("./build/", "build/")


def _test_runs(commands: list[str]) -> list[str]:
    return [
        # A run may carry a shell tail (the SDL leg maps exit 77 to SKIP); keep the binary part.
        command.split(";")[0].replace(".exe", "")
        for command in commands
        if command.startswith("build/") and " -o " not in command
    ]


def _link_outputs(commands: list[str]) -> set[str]:
    outputs = set()
    for command in commands:
        tokens = command.split()
        if tokens and tokens[0] == "gcc" and "-o" in tokens:
            target = tokens[tokens.index("-o") + 1]
            outputs.add(os.path.basename(target).replace(".exe", ""))
    return outputs


def _links_of(commands: list[str], binary: str) -> list[str]:
    """The gcc commands whose ``-o`` operand is ``binary``'s executable.

    A per-object selftest compiles its objects beneath a folder named after its binary (#4169),
    so a command that merely mentions the name is not its link.
    """
    output = re.compile(r"(?:^|\s)-o\s+(\S+)")
    return [c for c in commands if c.startswith("gcc") and any(
        os.path.basename(target).replace(".exe", "") == binary for target in output.findall(c))]


def _linked_words(commands: list[str], link: str) -> list[str]:
    """The words of ``link``, with the objects of a per-object selftest response file it reads.

    A dry run writes no ``link.rsp``, so make itself is asked for the objects the compile record
    would write there (``nk_selftest_objs`` of the rule set's folder and inputs, as
    tools/makefile_text.py reads them), under the assignments of the sub-make that ran the link.
    """
    words = link.split()
    responses = [word[1:] for word in words if word.startswith("@") and word.endswith("/link.rsp")]
    if not responses:
        return words
    make = _make_program()
    assert make is not None
    submakes = [c for c in commands if " --no-print-directory " in c and c.split()[0].lower().endswith(
        ("make", "make.exe")) and "-selftest-build" in c]
    assignments = [token for c in submakes[-1:] for token in shlex.split(c)
                   if re.match(r"^[A-Z_][A-Z0-9_]*=", token)]
    rules = selftest_object_rules(read_makefile(ROOT))
    probe = "nkprobe:" + "".join(
        f"\n\t@echo NKPROBE {rule.folder}/link.rsp $(call nk_selftest_objs,{rule.folder},{rule.inputs})"
        for rule in rules)
    result = subprocess.run(
        [make, "--no-print-directory", "-n", "CC=gcc", f"BUILD_ROOT={_SCRATCH}", *assignments,
         "--eval", probe, "nkprobe"],
        cwd=ROOT, capture_output=True, text=True, check=False,
    )
    if result.returncode != 0:
        raise AssertionError(f"the response-file probe failed:\n{result.stderr}")
    listed = {}
    for line in result.stdout.splitlines():
        probed = _fold_root(line.strip()).split()
        if probed[:2] == ["echo", "NKPROBE"] and len(probed) > 2:
            listed[probed[2]] = probed[3:]
    for response in responses:
        if response not in listed:
            raise AssertionError(f"{response} is no selftest rule set's response file: {sorted(listed)}")
        words += listed[response]
    return words


class NativeCoreTestsContractTests(unittest.TestCase):
    commands: list[str]

    @classmethod
    def setUpClass(cls) -> None:
        cls.commands = _dry_run("native-core-tests")

    def test_every_test_binary_the_target_links_is_run(self) -> None:
        """A selftest that is built and never run reports nothing. A run is the binary in
        command position: first on a line, or after a shell operator. An argument naming
        it (``--exe build/...``) is not one, and neither is a longer name that starts
        with it."""
        checked = 0
        for index, command in enumerate(self.commands):
            for link in re.finditer(r'\bgcc\b[^;&|]*?\s-o\s+"?(build/[^\s";&|]+)', command):
                target = link.group(1)
                name = os.path.basename(target).replace(".exe", "")
                if target.endswith(".o") or not (name.startswith("test_") or "_selftest" in name):
                    continue  # an object file, or a helper program a test starts itself
                if name in _LINK_ONLY:
                    continue
                checked += 1
                run = re.compile(r'(?:^|[;&|(]\s*)"?' + re.escape(target) + r'(?=$|[\s";&|)])')
                candidates = [command[link.end():], *self.commands[index + 1:]]
                with self.subTest(binary=os.path.basename(target)):
                    self.assertTrue(
                        any(run.search(later) for later in candidates),
                        f"{target} is linked by native-core-tests and nothing after the link runs it",
                    )
        self.assertGreater(checked, 50, "the dry run names too few test-binary links to check")

    @mock.patch.dict(os.environ, SDL3_DIR="", SDL3_PATH="")
    def test_linux_without_sdl3_skips_only_the_focused_media_prerequisite(self) -> None:
        # Override discovery so both routes run on the same host, including a Windows builder.
        linux = ("OS=", "HOST_KIND=Linux", "NK_REQUIRE_SDL3=0", "native-core-tests")
        absent = ("SDL3_PROVIDER=none", "SDL3_ERROR=missing")
        full = _dry_run(*linux, "SDL3_PROVIDER=system", "SDL3_ERROR=")
        subset = _dry_run(*linux, *absent)
        skip = "SKIP psmf-media-focused-selftest"
        self.assertTrue(any(skip in command for command in subset))
        for source in ("src/rt/sched.c", "src/rt/audio_sdl3.c"):
            self.assertFalse(any(source in command for command in subset), source)
        media = "psmf_media_focused_selftest"
        full_binaries = {name for name in _link_outputs(full) if not name.endswith(".o")}
        self.assertIn(media, full_binaries)
        self.assertEqual({name for name in _link_outputs(subset) if not name.endswith(".o")}, full_binaries - {media})
        self.assertEqual(_test_runs(subset), [run for run in _test_runs(full) if media not in run])
        for commands in (full, _dry_run(*linux, *absent, "NK_REQUIRE_SDL3=1"),
                         _dry_run(*linux, *absent, "psmf-media-focused-selftest"),
                         _dry_run(*linux, *absent, "HOST_KIND=Darwin")):
            self.assert_full_media_run(commands)

    @mock.patch.dict(os.environ, SDL3_DIR="", SDL3_PATH="")
    def test_invalid_sdl3_overrides_do_not_select_the_subset(self) -> None:
        linux = ("OS=", "HOST_KIND=Linux", "NK_REQUIRE_SDL3=0", "native-core-tests")
        missing = f"{_SCRATCH}/missing-sdl3"
        self.assert_full_media_run(_dry_run(*linux, f"SDL3_DIR={missing}"))
        for name in ("SDL3_DIR", "SDL3_PATH"):
            with self.subTest(name=name), mock.patch.dict(os.environ, {name: missing}):
                self.assert_full_media_run(_dry_run(*linux))

    def assert_full_media_run(self, commands: list[str]) -> None:
        self.assertFalse(any("SKIP psmf-media-focused-selftest" in command for command in commands))
        runs = [run for run in _test_runs(commands) if "psmf_media_focused_selftest" in run and "--fuzz-iters " in run]
        self.assertEqual(len(runs), 1, runs)

    def test_nk_ui_core_is_compiled_and_run_by_native_core_tests(self) -> None:
        compile_commands = [command for command in self.commands
                            if command.startswith("gcc") and "-o build/test_nk_ui_core" in command]
        self.assertEqual(len(compile_commands), 1, "nk_ui core test compile command")
        self.assertIn("-Isrc/ui", compile_commands[0])
        self.assertIn("-Ithird_party/clay", compile_commands[0])
        self.assertIn("tests/native/test_nk_ui_core.c", compile_commands[0])
        self.assertIn("src/ui/nk_ui_clay.c", compile_commands[0])
        self.assertIn("build/test_nk_ui_core", _test_runs(self.commands))

    def test_a_test_that_can_exit_77_is_run_so_that_77_is_a_skip(self) -> None:
        """test_player_state names a case a host cannot run NOT_RUN (a checkout with no working
        git) and exits 77, and so does test_launch_resolution (a folder link the host cannot
        make, or a Bring In path past its file-path limit, #3854); a bare run would stop
        native-core-tests there and no later test would run."""
        for binary in ("build/test_player_state", "build/test_launch_resolution"):
            run = [c for c in self.commands if c.replace(".exe", "").startswith(binary + ";")]
            self.assertEqual(len(run), 1, binary)
            self.assertIn("77", run[0], f"{binary}: exit 77 must be reported as SKIP")

    def test_nk_ui_focus_selftest_has_an_sdl_free_build_and_an_sdl_leg(self) -> None:
        plain = [c for c in self.commands if c.startswith("gcc") and " -o build/test_nk_ui_focus" in c
                 and "_sdl" not in c.split(" -o ", 1)[1]]
        sdl = [c for c in self.commands if c.startswith("gcc") and " -o build/test_nk_ui_focus_sdl" in c]
        self.assertEqual(len(plain), 1, "SDL-free focus test compile")
        self.assertEqual(len(sdl), 1, "SDL translation leg compile")
        self.assertNotIn("NK_UI_WITH_SDL3", plain[0])
        for command in (plain[0], sdl[0]):
            self.assertIn("tests/native/test_nk_ui_focus.c", command)
            self.assertIn("src/ui/nk_ui_sdl_input.c", command)
            self.assertIn("-DSR_SELFTEST_BUILD_ROOT=", command)
        run = [c for c in self.commands if c.startswith("build/test_nk_ui_focus_sdl")]
        self.assertEqual(len(run), 1)
        self.assertIn("--sdl-input", run[0])
        self.assertIn("77", run[0], "exit 77 must be reported as SKIP, not swallowed or failed")

    def test_core_sources_compile_once_per_flag_set(self) -> None:
        # Two shared object sets: the core flags, and the core flags plus -Isrc/player.
        compiles = [c for c in self.commands if " -c src/core/nk_font.c " in c]
        self.assertEqual(len(compiles), 2, "\n".join(compiles))

    def test_binaries_that_share_the_core_objects_link_them(self) -> None:
        linked = [c for c in self.commands
                  if c.startswith("gcc") and "build/native-core/" in c and " -o build/test_" in c]
        names = {os.path.basename(c.split(" -o ", 1)[1].split()[0]).replace(".exe", "")
                 for c in linked}
        for binary in ("test_core_catalog", "test_parsers_hostile", "test_manifest_parser",
                       "test_launch_resolution", "test_input_profile", "test_input_settings",
                       "test_package_builder", "test_xb_parser", "test_fuzz_parsers"):
            with self.subTest(binary=binary):
                self.assertIn(binary, names)

    def test_every_binary_the_target_runs_is_linked_by_it(self) -> None:
        outputs = _link_outputs(self.commands)
        runs = _test_runs(self.commands)
        self.assertTrue(runs, "native-core-tests runs no test binary")
        for run in runs:
            binary = os.path.basename(run.split()[0])
            with self.subTest(binary=binary):
                self.assertIn(binary, outputs)

    def test_target_does_not_recurse_into_make(self) -> None:
        recursive = [c for c in self.commands if "--no-print-directory" in c]
        self.assertEqual(recursive, [], "every sub-make re-parses the whole Makefile")


class SanitizerRecipeTests(unittest.TestCase):
    def test_each_make_output_keeps_its_sanitizers(self) -> None:
        # Inspect expanded recipes, including the recursive makes and every libchdr object.
        fuzz = "-fsanitize=address,undefined -fno-sanitize-recover=all"
        disc = "-fsanitize=undefined -fno-sanitize-recover=all"
        trap = "-fsanitize=undefined -fsanitize-trap=all"
        media = ["psmf_producer_media_selftest.o", "psmf_media_selftest.o"]
        parsers = ["test_fuzz_parsers", "psmf_producer_selftest.exe", *media, "psmf_media_selftest.exe"]
        other = ["savecrypt_selftest", *media, "psmf_media_focused_selftest.exe",
                 "psmf_producer_media_selftest_csc_mutant.o", "psmf_media_selftest_csc_mutant.o",
                 "psmf_media_selftest_csc_mutant.exe"]
        for goals, compiler, outputs in (
            (("native-core-tests", "NK_REQUIRE_SDL3=1"), "gcc",
             ["savecrypt_selftest", "psmf_producer_selftest.exe", *media, "psmf_media_focused_selftest.exe"]),
            (("psmf-media-selftest", "H264_FFMPEG=1"), "gcc", [*media, "psmf_media_selftest.exe"]),
            (("fuzz-parsers",), "gcc", parsers),
            (("fuzz-parsers", "CC=clang", f"FUZZ_SAN_FLAGS={trap}", f"DISC_EXPAND_UBSAN_FLAGS={trap}"), "clang", parsers),
            (("savecrypt-selftest", "psmf-media-focused-selftest", "psmf-media-selftest-csc-mutant"), "gcc", other),
        ):
            with self.subTest(goals=goals):
                expected = dict.fromkeys(outputs, trap if compiler == "clang" else fuzz)
                if "fuzz-parsers" in goals:
                    expected["test_disc_expand_ubsan"] = trap if compiler == "clang" else disc
                objects = 0
                for command in _dry_run("OS=", "HOST_KIND=Linux", *goals):
                    output = re.search(r" -o (\S+)", command)
                    if not output:
                        continue
                    name = Path(output[1]).name
                    if "/disc-expand-ubsan/" in output[1]:
                        objects += 1
                        flags = trap if compiler == "clang" else disc
                    elif name in expected:
                        flags = expected.pop(name)
                    else:
                        continue
                    actual = " ".join(re.findall(r"-f(?:no-)?sanitize\S*", command))
                    self.assertEqual((command.split()[0], actual), (compiler, flags), name)
                self.assertFalse(expected, f"missing sanitizer commands: {list(expected)}")
                if "fuzz-parsers" in goals:
                    self.assertGreater(objects, 0)


class StandaloneTestBinTargetTests(unittest.TestCase):
    """The *-test-bin targets stay buildable on their own; other tests invoke them directly."""

    def test_input_settings_and_package_builder_build_from_the_shared_objects(self) -> None:
        for goal, binary in (("input-settings-test-bin", "test_input_settings"),
                             ("package-builder-test-bin", "test_package_builder")):
            with self.subTest(goal=goal):
                commands = _dry_run(goal)
                self.assertTrue(any("build/native-core/player/nk_font.o" in c for c in commands))
                self.assertIn(binary, _link_outputs(commands))

    def test_only_two_tests_change_the_python_probe_bound(self) -> None:
        # The hung-wrapper case waits out the probe bound once per probe, so that test sets a
        # shorter one. test_player_state's stand-in Python always answers, so it waits longer
        # than any busy computer needs (#5520). Nothing else sets it: the player keeps 10 s.
        commands = _dry_run("package-builder-test-bin")
        self.assertTrue(any("-DPYTHON_VERSION_PROBE_TIMEOUT_MS=3000" in c and "src/player/package_builder.c" in c
                            for c in commands))
        makefile = read_makefile(ROOT)
        commands = _dry_run("player-state-test-bin")
        self.assertTrue(any("-DPYTHON_VERSION_PROBE_TIMEOUT_MS=120000" in c and "src/player/package_builder.c" in c
                            for c in commands))
        self.assertEqual(makefile.count("PYTHON_VERSION_PROBE_TIMEOUT_MS"), 2)
        source = (ROOT / "src" / "player" / "package_builder.c").read_text(encoding="utf-8")
        self.assertIn("#ifndef PYTHON_VERSION_PROBE_TIMEOUT_MS\n#define PYTHON_VERSION_PROBE_TIMEOUT_MS 10000\n#endif",
                      source)

    def test_player_state_keeps_its_seam_variant(self) -> None:
        commands = _dry_run("player-state-test-bin")
        self.assertTrue(any("-DNK_TITLE_MANIFEST_TEST_SEAMS" in c and "src/core/nk_font.c" in c
                            for c in commands))
        # The saves fault seams (#1883) compile into nk_zip.c and player_state.c here only.
        self.assertTrue(any("-DNK_SAVES_TEST_SEAMS" in c and "src/core/nk_zip.c" in c
                            and "src/player/player_state.c" in c for c in commands))
        # The monitor's live-read seam (#306) compiles into player_state.c here only.
        self.assertTrue(any("-DNK_PLAYER_STATE_TEST_SEAMS" in c
                            and "src/player/player_state.c" in c for c in commands))


class NkUiInventoryTests(unittest.TestCase):
    """mk/nk_ui.mk and CMakeLists.txt keep one nk_ui source inventory, and every path in it is
    a file the build can compile: a list naming a missing file breaks the first rule wired to it."""

    @staticmethod
    def _make_paths() -> dict[str, list[str]]:
        text = (ROOT / "mk" / "nk_ui.mk").read_text(encoding="utf-8").replace("\\\n", " ")
        return {match.group(1): [w for w in match.group(2).split() if w.endswith(".c")]
                for match in re.finditer(r"^(NK_UI_\w+)\s*:?=(.*)$", text, re.M)}

    @staticmethod
    def _cmake_paths() -> dict[str, list[str]]:
        text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        return {match.group(1): [w for w in match.group(2).split() if w.endswith(".c")]
                for match in re.finditer(r"^set\((NK_UI_\w+)\s([^)]*)\)", text, re.M)}

    def test_every_listed_nk_ui_source_exists(self) -> None:
        for origin, lists in (("mk/nk_ui.mk", self._make_paths()),
                              ("CMakeLists.txt", self._cmake_paths())):
            self.assertTrue(lists, origin)
            for name, paths in lists.items():
                for path in paths:
                    with self.subTest(origin=origin, list=name, path=path):
                        self.assertTrue((ROOT / path).is_file(), f"{origin} {name} names {path}")


class DialogRenderSelftestWiringTests(unittest.TestCase):
    """The dialog variant's link has the object and the shared prerequisites (#3753).

    A clean Windows tree linked the dialog binary before
    build/.../gui_dialog_render_selftest.o existed. The target's dry run is the dependency
    graph make executes, so the compile must come first and the link must name the object.
    The dialog link also needs the plain link's prerequisites (the generated title config,
    ge.o, the H.264 objects); without them a clean build fails compiling title_config.c.
    """

    def test_the_link_follows_the_object_compile(self) -> None:
        commands = _dry_run("hle-dialog-render-selftest")
        compiles = [(index, c) for index, c in enumerate(commands)
                    if c.startswith("gcc") and " -c src/rt/gui.c " in c]
        # The link's sub-make has the object as a prerequisite of its own (#4169). A dry run makes
        # nothing, so the sub-make lists the outer compile again, word for word; a real build finds
        # the object made. Any other compile of gui.c is a second object or flag set.
        self.assertEqual(len({c for _index, c in compiles}), 1, "\n".join(c for _index, c in compiles))
        object_path = compiles[0][1].split(" -o ", 1)[1].split()[0]
        links = _links_of(commands, "hle_dialog_render_selftest")
        self.assertEqual(len(links), 1, "\n".join(commands))
        self.assertIn(object_path, _linked_words(commands, links[0]), f"no link command names {object_path}")
        self.assertLess(
            max(index for index, _c in compiles), commands.index(links[0]),
            "the dialog link ran before gui_dialog_render_selftest.o was compiled (#3753)",
        )

    def test_the_link_keeps_the_shared_prerequisites(self) -> None:
        commands = _dry_run("hle-dialog-render-selftest")
        headers = [c for c in commands
                   if "sr_title_config.h" in c and "--output" in c and "title_config" in c]
        self.assertEqual(len(headers), 1, "\n".join(commands))
        links = _links_of(commands, "hle_dialog_render_selftest")
        self.assertEqual(len(links), 1, "\n".join(commands))
        self.assertLess(
            commands.index(headers[0]), commands.index(links[0]),
            "the dialog link ran before the generic title config was generated (#3753)",
        )


#: A program with one planted defect for each sanitizer. Its argument names the defect, and volatile
#: hides it from the compiler. Nothing in the program checks anything, so only a live sanitizer
#: keeps a run from its last line.
_BROKEN_PROGRAM = """\
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    const char *defect = argc > 1 ? argv[1] : "none";
    volatile int zero = 0;
    char *volatile block = (char *)malloc(8);
    if (!block) return 3;
    if (!strcmp(defect, "address")) block[8 + zero] = 1;
    if (!strcmp(defect, "undefined")) { volatile int sum = INT_MAX - zero; sum = sum + 1; }
    if (!strcmp(defect, "float-cast-overflow")) { volatile double huge = 1e30; zero = (int)huge; }
    if (!strcmp(defect, "pointer-overflow")) { char *volatile none = NULL; none = none + 1; }
    free(block);
    puts("reached the end");
    return 0;
}
"""


class SanitizerLivenessTests(unittest.TestCase):
    """The sanitizers that hosted CI builds with end a broken program (#2575).

    A flag that a compiler drops, or a finding that a run survives, would let every sanitizer build
    pass. CI runs this class before those builds, with NK_SANITIZERS_REQUIRED=1: a compiler or a
    sanitizer that is missing then fails, and skips elsewhere.
    """

    #: Every sanitizer build of the native_tools job: the compiler, then its flags.
    #: tools/test_public_ci_wiring.py fails when the job or its Makefiles use another.
    BUILDS = (
        ("gcc", "-fsanitize=address,undefined -fno-sanitize-recover=all"),
        ("gcc", "-fsanitize=undefined -fno-sanitize-recover=all"),
        ("gcc", "-fsanitize=undefined,float-cast-overflow -fno-sanitize-recover=all"),
        ("g++", "-fsanitize=undefined,float-cast-overflow -fno-sanitize-recover=all"),
        ("gcc", "-fsanitize=address,undefined,float-cast-overflow -fno-sanitize-recover=all"),
        ("clang", "-fsanitize=undefined -fsanitize-trap=all"),
    )
    #: What each sanitizer says about its defect. Trap mode says nothing: a signal ends the run.
    REPORTS = {
        "address": "ERROR: AddressSanitizer: heap-buffer-overflow",
        "undefined": "runtime error: signed integer overflow",
        "float-cast-overflow": "runtime error: 1e+30 is outside the range of representable values",
        "pointer-overflow": "runtime error: applying non-zero offset 1 to null pointer",
    }

    def missing(self, reason: str) -> NoReturn:
        if os.environ.get("NK_SANITIZERS_REQUIRED") == "1":
            self.fail(reason)
        raise unittest.SkipTest(f"NOT_RUN: {reason}")

    def survivors(self, compiler: str, flags: str, **environment: str) -> list[str]:
        """The defects that a program built with these flags survives: none while its sanitizers are alive."""
        if "-fsanitize-trap=all" in flags and os.name != "posix":
            self.missing("trap verification requires POSIX signal exit codes")
        if shutil.which(compiler) is None:
            self.missing(f"{compiler} is not on PATH")
        with tempfile.TemporaryDirectory(prefix="nk-sanitizer-") as tmp:
            source, program = Path(tmp) / "broken.c", Path(tmp) / "broken"
            source.write_text(_BROKEN_PROGRAM, encoding="utf-8")

            def run(*argv: str) -> subprocess.CompletedProcess[str]:
                return subprocess.run(argv, env={**os.environ, **environment}, capture_output=True, text=True,
                                      timeout=120, check=False)

            built = run(compiler, "-O1", *flags.split(), str(source), "-o", str(program))
            if built.returncode:
                self.missing(f"{compiler} cannot build with {flags}: {built.stderr.strip()[-300:]}")
            sound = run(str(program), "none")
            self.assertEqual((sound.returncode, sound.stdout.strip()), (0, "reached the end"), sound.stderr)
            defects = [name for names in re.findall(r"-fsanitize=(\S+)", flags) for name in names.split(",")]
            if compiler == "clang" and "undefined" in defects:
                # The reason CI builds the parser selftests a second time (#3523). An offset of zero is
                # no defect to clang 20 and later, so the planted one is not zero.
                defects.append("pointer-overflow")
            survived = []
            for defect in defects:
                broken = run(str(program), defect)
                if "-fsanitize-trap=all" in flags:
                    reported = broken.returncode in (-signal.SIGILL, -signal.SIGTRAP)
                else:
                    reported = self.REPORTS[defect] in broken.stderr
                if "reached the end" in broken.stdout or not broken.returncode or not reported:
                    survived.append(defect)
            return survived

    def test_a_missing_compiler_fails_only_where_ci_requires_it(self) -> None:
        for required, outcome in (("1", self.failureException), ("", unittest.SkipTest)):
            with self.subTest(required=required), mock.patch.dict(os.environ, NK_SANITIZERS_REQUIRED=required):
                with self.assertRaises(outcome):
                    self.survivors("nk-no-such-compiler", "-fsanitize=address")

    def test_each_sanitizer_build_ends_a_broken_program(self) -> None:
        for compiler, flags in self.BUILDS:
            with self.subTest(compiler=compiler, flags=flags):
                self.assertEqual(self.survivors(compiler, flags), [])

    def test_an_early_exit_or_unrelated_signal_is_not_a_trap(self) -> None:
        for stop in ("return 3;", "abort();"):
            program = _BROKEN_PROGRAM.replace("sum = sum + 1;", stop)
            with self.subTest(stop=stop), mock.patch.object(sys.modules[__name__], "_BROKEN_PROGRAM", program):
                self.assertEqual(self.survivors("clang", "-fsanitize=undefined -fsanitize-trap=all"), ["undefined"])

    def test_a_sanitizer_that_lets_a_broken_program_pass_is_noticed(self) -> None:
        recover = "-fno-sanitize-recover=all"
        for label, compiler, flags, environment, expected in (
            ("the run goes on after the report", "gcc", "-fsanitize=undefined", {}, ["undefined"]),
            ("a later flag switches it off", "gcc", "-fsanitize=address -fno-sanitize=address", {}, ["address"]),
            ("one check is left out", "clang",
             "-fsanitize=undefined -fsanitize-trap=all -fno-sanitize=pointer-overflow", {}, ["pointer-overflow"]),
            ("the job's environment hides the exit status", "gcc", f"-fsanitize=address,undefined {recover}",
             {"ASAN_OPTIONS": "exitcode=0"}, ["address"]),
        ):
            with self.subTest(label):
                self.assertEqual(self.survivors(compiler, flags, **environment), expected)


if __name__ == "__main__":
    unittest.main()
