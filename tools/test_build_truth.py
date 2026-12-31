# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Regression tests for compiler-profile and transitive-header build truth."""

from __future__ import annotations

import ast
from collections.abc import Callable, Sequence
from concurrent.futures import Future, ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from typing import ClassVar, TypeVar, cast
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
PROFILE_TOOL = ROOT / "tools" / "build_profile.py"
COMMON_MK = ROOT / "mk" / "build_common.mk"
sys.path.insert(0, str(ROOT / "tools"))

import build_profile
import codegen
import hle_sources
import title_codegen_plan
from makefile_text import read_makefile, selftest_object_rules  # noqa: E402


_MTIME_MARGIN_NS = 2_000_000_000

#: Runs the repository's profile tool without ever spelling its path on a command
#: line, so a checkout under a path containing spaces still works. The path rides
#: in the environment, the only transport a command interpreter cannot split.
PROFILE_TOOL_ENV = "NK_PROFILE_TOOL"
PROFILE_TOOL_LAUNCH = (
    "import os, runpy, sys; p = os.environ['" + PROFILE_TOOL_ENV + "']; "
    "sys.argv[0] = p; runpy.run_path(p, run_name='__main__')"
)


#: The build fixture's clock (#6053). A run of make compares file times, and the computer's clock can be set
#: back by a second or two between two of them: a file is then "in the future" or older than what it was made
#: from, and make rightly builds it again. So each recipe of the fixture gives what it made the next time
#: of a counter, all of them long past. The times then follow the order the work was done in, whatever
#: the clock does. A file that something touches out of turn has the computer's time, newer than all of
#: these, and still causes the rebuild that the tests refuse.
TICK_TOOL = "tick.py"
TICK_START = 1_000_000_000   # 2001-09-09, before any computer's clock today
TICK_SECONDS = 10            # coarser than any file system's times
TICK_SOURCE = f"""\
import os, sys
with open("ticks", "ab") as count:
    count.write(b".")
    tick = {TICK_START} + {TICK_SECONDS} * count.tell()
for name in sys.argv[1:]:
    os.utime(name, (tick, tick))
"""


def _set_mtime_after(path: Path, *references: Path) -> None:
    """Set ``path`` newer than the references without waiting for the clock."""
    latest = path.stat().st_mtime_ns
    if references:
        latest = max(latest, *(reference.stat().st_mtime_ns for reference in references))
    target = max(latest, time.time_ns()) + _MTIME_MARGIN_NS
    os.utime(path, ns=(target, target))


def _set_mtime_before(path: Path) -> None:
    """Move a fixture output into the past without waiting for the clock."""
    target = min(path.stat().st_mtime_ns, time.time_ns()) - _MTIME_MARGIN_NS
    os.utime(path, ns=(target, target))


def _make_safe_temp_dir(prefix: str) -> Path:
    """A new temporary directory whose path GNU Make can name (no whitespace).

    On a Windows profile whose name contains a space the temporary directory does
    too; its 8.3 short form is used then. Without one the calling test is skipped
    with the remedy instead of failing on the Makefile's space guard.
    """
    created = Path(tempfile.mkdtemp(prefix=prefix))
    if not any(char.isspace() for char in created.as_posix()):
        return created
    short = title_codegen_plan._windows_short_path(created)
    if short is not None and not any(char.isspace() for char in short.as_posix()):
        return cast(Path, short)
    shutil.rmtree(created, ignore_errors=True)
    raise unittest.SkipTest(
        f"the temporary directory {created} contains whitespace GNU Make cannot name and "
        "has no 8.3 short form; point TMP/TEMP at a folder without spaces"
    )


def _make_safe_fixture_dir(name: str) -> Path:
    """A BUILD_DIR a lifecycle test may hand to Make.

    Not derived from the repository root on purpose. GNU Make splits a target or
    prerequisite name on whitespace, so a BUILD_DIR that inherits a space from the
    checkout path (`C:/some path/repo/build/...`) never reaches the recipe intact:
    Make binds the first fragment as the target and treats the rest as goals, so
    `clean` deletes a directory the caller never named and the parse-time mkdir
    creates a `spaces/...` tree in the repository root. The Makefile now refuses
    such a BUILD_DIR outright; these tests must therefore pass a path Make can
    represent, and a temporary directory is also the right place for a fixture.
    """
    return _make_safe_temp_dir(f"nakagawa-lifecycle-{name}-") / "build"


def _matched(match: re.Match[str] | None) -> re.Match[str]:
    """Return a regex match at call sites that already rely on it being present."""
    return cast(re.Match[str], match)


#: Make goals that delete files. A test may run one only against scratch roots.
DESTRUCTIVE_MAKE_GOALS = frozenset({"clean", "clean-fixtures", "distclean", "tidy", "clean-all"})

#: The ephemeral logs distclean and clean-all remove from LOG_DIR; any other log stays.
EPHEMERAL_LOG_NAMES = (
    "build_out_recomp.log", "build_err_recomp.log", "recomp_err.log", "obj_err.log",
    "link_err.log", "stdout_run.log", "stderr_run.log",
)


def _scratch_build_root(test: unittest.TestCase, name: str) -> Path:
    """A Make-safe scratch BUILD_ROOT, removed when ``test`` finishes.

    Any goal other than `help` writes beneath BUILD_ROOT while Make parses (the
    per-title BUILD_DIR, its profile stamps, the SDL3 discovery cache), and a
    changed profile stamp invalidates the objects already there. A probe that
    only wants a printed value therefore still runs against a scratch root, so
    it cannot rewrite or invalidate a developer's real build tree.
    """
    build_root = _make_safe_fixture_dir(name)
    test.addCleanup(shutil.rmtree, build_root.parent, True)
    return build_root


def _class_scratch_build_root(cls: type[unittest.TestCase], name: str) -> Path:
    """A scratch BUILD_ROOT shared by one test class, exported to its environment.

    The package planner (tools/title_codegen_plan.py) runs its own Make with the
    caller's environment, so a class that packages a title cannot pass BUILD_ROOT on a
    command line it never builds. Exporting it for the class (and restoring the
    environment afterwards) sends those runs to the scratch tree too. The directory is
    removed when the class finishes.
    """
    build_root = _make_safe_fixture_dir(name)
    cls.addClassCleanup(shutil.rmtree, build_root.parent, True)
    patcher = mock.patch.dict(os.environ, {"BUILD_ROOT": build_root.as_posix()})
    patcher.start()
    cls.addClassCleanup(patcher.stop)
    return build_root


def _reaches_checkout(path: Path) -> bool:
    """True when ``path`` is the repository checkout, lies inside it, or contains it."""
    resolved = path.resolve()
    return resolved.is_relative_to(ROOT) or ROOT.is_relative_to(resolved)


def _run_scratch_make(
    make: str, *arguments: str, build_root: Path, log_dir: Path
) -> subprocess.CompletedProcess:
    """Run the REAL repository Makefile with BUILD_ROOT and LOG_DIR on a scratch tree.

    Every lifecycle goal deletes beneath those two roots, and every parse-time write
    a goal makes (the per-title BUILD_DIR, profile stamps, the SDL3 discovery cache)
    lands beneath BUILD_ROOT. Pointing both away from the checkout is what keeps a
    suite run from emptying a developer's real build/ (private title builds,
    packages) and logs/. A root that would reach the checkout is refused before
    Make starts.
    """
    for variable, root in (("BUILD_ROOT", build_root), ("LOG_DIR", log_dir)):
        if _reaches_checkout(root):
            raise AssertionError(
                f"{variable}={root} reaches the repository checkout; a test may only "
                "run a destructive Make goal against a scratch tree"
            )
    return subprocess.run(
        [make, "--no-print-directory", *arguments,
         f"BUILD_ROOT={build_root.as_posix()}", f"LOG_DIR={log_dir.as_posix()}"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=False,
    )


_Item = TypeVar("_Item")
_Result = TypeVar("_Result")

#: Worker threads for independent Make probes. Every probe is a separate Make process whose
#: cost is process start-up (a Make parse runs about eight helper processes), so the cases
#: of one test overlap well; four keeps a busy or small machine from being flooded.
_PROBE_WORKERS = max(1, min(4, os.cpu_count() or 1))


def _concurrently(
    function: Callable[[_Item], _Result], items: Sequence[_Item]
) -> list[Future[_Result]]:
    """Run ``function`` on each item on a small thread pool; return the finished futures, in order.

    A caller checks each case under its own ``subTest`` by calling ``future.result()``, which
    re-raises the AssertionError (or any error) the job raised, so a failure is still
    reported against the case that produced it. Jobs must not share a BUILD_ROOT: the SDL3
    discovery fragment and the profile stamps are written beneath it while Make parses, and
    two parses writing one root race. Give each job ``_job_root``. A job must not skip
    (``skipTest``) or touch the TestCase's subTest state; it only runs a process and asserts.
    """
    with ThreadPoolExecutor(max_workers=max(1, min(_PROBE_WORKERS, len(items)))) as pool:
        futures = [pool.submit(function, item) for item in items]
    return futures


def _job_root(parent: Path, label: object) -> Path:
    """A BUILD_ROOT of its own for one concurrent probe, beneath ``parent``."""
    return parent / f"job-{label}"


class BuildTruthTests(unittest.TestCase):
    def setUp(self) -> None:
        self.make = shutil.which("mingw32-make") or shutil.which("make")
        self.cc = os.environ.get("CC")
        if not self.cc:
            self.cc = "gcc" if shutil.which("gcc") else ("cc" if shutil.which("cc") else None)
        if not self.cc:
            self.skipTest("TOOLCHAIN_MISSING: a C compiler is required")
        if not self.make:
            self.skipTest("GNU Make is required")
        self.temp = tempfile.TemporaryDirectory(prefix="nakagawa-build-truth-")
        self.root = Path(self.temp.name)
        (self.root / "build").mkdir()
        # The real shared make fragment, copied in so the fixture `include`s a
        # relative name. GNU Make cannot name a file whose path contains a space
        # -- not as a target, not as a prerequisite, and not even in an
        # `include` (quotes are kept as literal filename bytes by Make 4.4) --
        # so a checkout under `C:/some path/repo` cannot be referenced from a
        # fixture at all. Copying the fragment keeps its DEPFLAGS authoritative
        # while leaving the fixture's Make-visible names space-free.
        shutil.copyfile(COMMON_MK, self.root / COMMON_MK.name)
        (self.root / "inner.h").write_text("#define INNER_TOKEN 1\n", encoding="ascii")
        (self.root / "outer.h").write_text('#include "inner.h"\n', encoding="ascii")
        (self.root / "dependent.c").write_text(
            '#include "outer.h"\nint dependent(void) { return INNER_TOKEN; }\n',
            encoding="ascii",
        )
        (self.root / "unrelated.c").write_text(
            "int unrelated(void) { return 7; }\n", encoding="ascii"
        )
        # The profile tool is addressed through the environment, never through a
        # Make-visible name or a command-line argument. A checkout whose own path
        # contains a space cannot be spelled on a command line at all: sh and
        # cmd.exe both split it, so the tool would be handed a truncated path.
        # The `-c` launcher is the same shape the repository Makefile already
        # uses for its own inline Python, so it behaves identically under sh and
        # under the cmd.exe fallback.
        #
        # The tool is therefore deliberately NOT a prerequisite here (Make cannot
        # name it), so the stamp's staleness rests on the profile identity alone.
        # The tool dependency edge this fixture used to model lives in the
        # repository Makefile as `$(RUNTIME_PROFILE_STAMP): $(BUILD_PROFILE_TOOL)`,
        # where the tool is a repository-relative name; that edge is asserted in
        # test_repository_rules_keep_the_profile_tool_dependency.
        profile_run = PROFILE_TOOL_LAUNCH
        (self.root / "Makefile").write_text(
            textwrap.dedent(
                f"""
                PYTHON ?= python
                CC ?= gcc
                PROFILE_FLAGS ?= -O0
                BUILD := build
                PROFILE_RUN := -c "{profile_run}"
                include {COMMON_MK.name}
                PROFILE_HASH := $(shell "$(PYTHON)" $(PROFILE_RUN) hash --compiler "$(CC)" --entry "PROFILE_FLAGS=$(PROFILE_FLAGS)")
                PROFILE_STAMP := $(BUILD)/.profile-$(PROFILE_HASH)
                PROFILE_MANIFEST := $(BUILD)/profile.json
                OBJS := $(BUILD)/dependent.o $(BUILD)/unrelated.o

                .PHONY: all
                all: $(OBJS)

                $(PROFILE_STAMP):
                \t"$(PYTHON)" $(PROFILE_RUN) record --output $(PROFILE_MANIFEST) --section runtime --compiler "$(CC)" --entry "PROFILE_FLAGS=$(PROFILE_FLAGS)" --stamp "$@" --stale-glob ".profile-*" $(foreach obj,$(OBJS),--invalidate "$(obj)")
                \t@"$(PYTHON)" {TICK_TOOL} "$@"

                $(BUILD)/%.o: %.c $(PROFILE_STAMP)
                \t@echo COMPILE $<
                \t"$(CC)" $(PROFILE_FLAGS) $(DEPFLAGS) -c $< -o $@
                \t@"$(PYTHON)" {TICK_TOOL} "$@" "$(@:.o=.d)"

                -include $(PROFILE_STAMP)
                -include $(OBJS:.o=.d)
                """
            ).lstrip(),
            encoding="utf-8",
            newline="\n",
        )
        (self.root / TICK_TOOL).write_text(TICK_SOURCE, encoding="ascii")
        self.tick(*(path.name for path in self.root.iterdir() if path.is_file()))

    def tearDown(self) -> None:
        self.temp.cleanup()

    def tick(self, *names: str) -> None:
        """Give files of the fixture the next time of its clock, as its recipes do."""
        subprocess.run([sys.executable, TICK_TOOL, *names], cwd=self.root, check=True)

    def edit(self, name: str, text: str) -> None:
        """Change a source of the fixture after everything built so far."""
        (self.root / name).write_text(text, encoding="ascii")
        self.tick(name)

    def not_yet(self) -> set[str]:
        """The fixture's files whose time has not come yet. Make warns of them too, but MSYS2's
        mingw32-make does not. The margin is for a file that was touched a moment ago."""
        now = time.time() + 0.5
        return {path.name for path in self.root.rglob("*") if path.is_file() and path.stat().st_mtime > now}

    def run_make(self, flags: str) -> str:
        # Before make runs: a second or two ahead is over by the time it is done.
        self.ahead = self.not_yet()
        env = dict(os.environ)
        env[PROFILE_TOOL_ENV] = str(PROFILE_TOOL)
        proc = subprocess.run(
            [cast(str, self.make), "--no-print-directory", f"CC={self.cc}", f"PROFILE_FLAGS={flags}"],
            cwd=self.root,
            env=env,
            check=False,
            capture_output=True,
            text=True,
        )
        if proc.returncode:
            self.fail(f"make failed ({proc.returncode}):\n{proc.stdout}{proc.stderr}")
        return cast(str, proc.stdout + proc.stderr)

    def assert_compiled(self, output: str, *sources: str) -> None:
        compiled = {
            line.removeprefix("COMPILE ").strip()
            for line in output.splitlines()
            if line.startswith("COMPILE ")
        }
        early = sorted(self.ahead | self.not_yet())
        self.assertEqual(
            compiled, set(sources),
            f"a file's time has not come yet, so look at the computer's clock first: {', '.join(early)}\n{output}"
            if early else output,
        )

    def test_transitive_headers_and_profiles_drive_exact_rebuilds(self) -> None:
        self.assert_compiled(self.run_make("-O0"), "dependent.c", "unrelated.c")
        self.assert_compiled(self.run_make("-O0"))

        self.edit("inner.h", "#define INNER_TOKEN 2\n")
        self.assert_compiled(self.run_make("-O0"), "dependent.c")
        self.assert_compiled(self.run_make("-O0"))

        self.assert_compiled(self.run_make("-O2"), "dependent.c", "unrelated.c")
        self.assert_compiled(self.run_make("-O2"))
        self.assert_compiled(self.run_make("-O0"), "dependent.c", "unrelated.c")

        (self.root / "inner.h").rename(self.root / "renamed.h")
        self.edit("outer.h", '#include "renamed.h"\n')
        self.assert_compiled(self.run_make("-O0"), "dependent.c")
        self.assert_compiled(self.run_make("-O0"))

        manifest = json.loads((self.root / "build" / "profile.json").read_text())
        self.assertEqual(manifest["sections"]["runtime"]["entries"], ["PROFILE_FLAGS=-O0"])

    def test_the_clock_decides_nothing_and_a_needless_rebuild_still_fails(self) -> None:
        """#6053: every time make compares in the fixture is the fixture's own, in the order of the work, so a
        clock that is set back can't cause a rebuild. A build that touches the profile once more does, and
        is refused; and where a file's time has not come yet, the failure names the clock first."""
        self.assert_compiled(self.run_make("-O0"), "dependent.c", "unrelated.c")
        build = self.root / "build"
        (stamp,) = build.glob(".profile-*")
        made = [build / f"{stem}{suffix}" for stem in ("dependent", "unrelated") for suffix in (".o", ".d")]
        given = [path for path in self.root.iterdir() if path.is_file() and path.name != "ticks"]
        last_given = max(path.stat().st_mtime for path in given)
        self.assertLess(TICK_START, min(path.stat().st_mtime for path in given))
        self.assertLess(last_given, stamp.stat().st_mtime)
        for path in made:
            self.assertLess(stamp.stat().st_mtime, path.stat().st_mtime, path.name)
            self.assertLess(path.stat().st_mtime, TICK_START + 100 * TICK_SECONDS, path.name)

        for ahead in (0, 2, 3600):
            with self.subTest(ahead=ahead):
                now = time.time() + ahead
                os.utime(stamp, (now, now))
                with self.assertRaisesRegex(AssertionError, "COMPILE") as refused:
                    self.assert_compiled(self.run_make("-O0"))
                blamed = f"look at the computer's clock first: {stamp.name}" in str(refused.exception)
                self.assertEqual(blamed, ahead > 0, str(refused.exception))

    def test_repository_rules_do_not_keep_manager_object_lists(self) -> None:
        makefile = read_makefile(ROOT)
        manager = (ROOT / "tools" / "nk_manager.ps1").read_text(encoding="utf-8")
        self.assertIn("$(DEPFLAGS) -c", makefile)
        self.assertIn("$(RUNTIME_PROFILE_STAMP)", makefile)
        self.assertIn("$(RECOMP_PROFILE_STAMP)", makefile)
        self.assertNotIn("$staleObjs", manager)
        self.assertNotIn("Skipping shader recompile", manager)

    def test_repository_rules_keep_the_profile_tool_dependency(self) -> None:
        """The profile stamps depend on the tool that writes them.

        The build-truth fixture cannot model this edge: GNU Make cannot name a
        file whose path contains a space, so a fixture rooted under a checkout
        such as `C:/some path/repo` can never put the tool in a prerequisite
        list. The repository Makefile has no such constraint -- it names the tool
        relatively -- so the edge is pinned here, where it is real.
        """
        makefile = read_makefile(ROOT)
        self.assertIn("BUILD_PROFILE_TOOL := tools/build_profile.py", makefile)
        for stamp in ("$(RUNTIME_PROFILE_STAMP)", "$(RECOMP_PROFILE_STAMP)",
                      "$(CODEGEN_PROFILE_STAMP)", "$(TITLE_CONFIG_STAMP)"):
            self.assertIn(
                f"{stamp}: $(BUILD_PROFILE_TOOL)", makefile,
                f"{stamp} must depend on the tool that writes it",
            )

    def test_forced_same_profile_recipe_does_not_invalidate_objects(self) -> None:
        stamp = self.root / "build" / ".profile-same"
        obj = self.root / "build" / "dependent.o"
        obj.write_bytes(b"object")
        build_profile.activate_stamp(
            stamp, ".profile-*", "same", invalidate=[obj]
        )
        self.assertFalse(obj.exists())
        obj.write_bytes(b"object")
        build_profile.activate_stamp(
            stamp, ".profile-*", "same", invalidate=[obj]
        )
        self.assertTrue(obj.exists())


class CpuStateAbiTests(unittest.TestCase):
    """The native and generated sides must agree on the versioned CpuState ABI."""

    def setUp(self) -> None:
        # An explicit CC may be a compound command (e.g. "ccache gcc"), as Make
        # accepts; a PATH-resolved compiler is a single path and is not split.
        configured = os.environ.get("CC")
        if configured:
            self.cc_command = shlex.split(configured)
        else:
            found = shutil.which("gcc") or shutil.which("cc")
            self.cc_command = [found] if found else []
        if not self.cc_command:
            self.skipTest("TOOLCHAIN_MISSING: a C compiler is required")
        self.cc = " ".join(self.cc_command)
        self.temp = tempfile.TemporaryDirectory(prefix="nakagawa-cpustate-abi-")
        self.work = Path(self.temp.name)

    def tearDown(self) -> None:
        self.temp.cleanup()

    def _compile(self, source: Path, include_dir: Path, output: Path) -> subprocess.CompletedProcess:
        return subprocess.run(
            [*self.cc_command, "-std=c11", "-I", str(include_dir), "-c", str(source),
             "-o", str(output)],
            cwd=ROOT,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
        )

    def test_cpustate_v3_layout_and_generated_header_guard(self) -> None:
        layout_source = self.work / "layout.c"
        layout_source.write_text(
            textwrap.dedent(
                """
                #include <stddef.h>
                #include "recomp.h"

                _Static_assert(SR_CPUSTATE_ABI_VERSION == 3u, "ABI version");
                _Static_assert(offsetof(CpuState, cop0) == 852u, "cop0 offset");
                _Static_assert(offsetof(CpuState, next_pc) == 980u, "next_pc offset");
                _Static_assert(offsetof(CpuState, in_delay_slot) == 984u, "delay offset");
                _Static_assert(offsetof(CpuState, flow_kind) == 988u, "flow kind offset");
                _Static_assert(offsetof(CpuState, flow_target) == 992u, "flow target offset");
                _Static_assert(offsetof(CpuState, llbit) == 996u, "llbit offset");
                _Static_assert(sizeof(CpuState) == 1000u, "CpuState size");

                int abi_probe(void) {
                    CpuState state = {0};
                    *sr_cp0_status_ptr(&state) = 0x12345678u;
                    return state.cop0[SR_CP0_STATUS] != 0x12345678u;
                }
                """
            ).lstrip(),
            encoding="ascii",
        )
        layout = self._compile(layout_source, ROOT / "src" / "rt", self.work / "layout.o")
        self.assertEqual(
            layout.returncode,
            0,
            "the base runtime must compile the asserted CpuState ABI:\n"
            + layout.stdout
            + layout.stderr,
        )

        stale_dir = self.work / "stale"
        stale_dir.mkdir()
        generated_header = stale_dir / "generated_funcs.h"
        codegen.write_funcs_header(generated_header, [0x00001000])
        (stale_dir / "recomp.h").write_text(
            "#include <stdint.h>\n"
            "#define SR_CPUSTATE_ABI_VERSION 1u\n"
            "typedef struct CpuState CpuState;\n",
            encoding="ascii",
        )
        stale_source = stale_dir / "stale.c"
        stale_source.write_text('#include "generated_funcs.h"\n', encoding="ascii")
        stale = self._compile(stale_source, stale_dir, self.work / "stale.o")
        self.assertNotEqual(
            stale.returncode,
            0,
            "a generated header must reject a runtime with a mismatched ABI version",
        )
        self.assertRegex(stale.stdout + stale.stderr, r"SR_CPUSTATE_ABI_VERSION|CpuState ABI version")


class CompilerIdentityTests(unittest.TestCase):
    """A compiler named by a native path keeps its identity in the profile hash."""

    def test_a_native_interpreter_path_is_run_not_reported_unavailable(self) -> None:
        # On Windows sys.executable is a backslash path (often with a space): POSIX splitting
        # used to turn it into a name that does not exist and hash a fixed "unavailable" text.
        expected = f"Python {sys.version_info.major}.{sys.version_info.minor}"
        for command in (sys.executable, f'"{sys.executable}" -I'):
            with self.subTest(command=command):
                identity = build_profile.compiler_identity(command)
                self.assertTrue(identity["version"].startswith(expected), identity["version"])
                self.assertEqual(Path(identity["executable"]).resolve(), Path(sys.executable).resolve())


class CpuStateAbiProfileTests(unittest.TestCase):
    """Profile hashing needs no compiler; keep it out of the compiler-gated suite."""

    def test_profile_hash_tracks_recomp_header_content(self) -> None:
        compiler = "cc-placeholder-for-profile-hash"
        with tempfile.TemporaryDirectory(prefix="nakagawa-cpustate-profile-") as temp:
            header = Path(temp) / "recomp.h"
            header.write_text("#define SR_CPUSTATE_ABI_VERSION 2u\n", encoding="ascii")
            first = build_profile.profile_hash(
                build_profile.profile_payload(compiler, ["RECOMP_FLAGS=-O0"], files=[str(header)])
            )
            header.write_text("#define SR_CPUSTATE_ABI_VERSION 3u\n", encoding="ascii")
            second = build_profile.profile_hash(
                build_profile.profile_payload(compiler, ["RECOMP_FLAGS=-O0"], files=[str(header)])
            )
            self.assertNotEqual(first, second)

            makefile = read_makefile(ROOT)
            self.assertIn('CPU_STATE_ABI_HEADER := src/rt/recomp.h', makefile)
            self.assertIn('--file "$(CPU_STATE_ABI_HEADER)"', makefile)


SDL3VK_C = "src/rt/gpu_sdl3vk/sdl3vk.c"
FBCAP_C = "src/rt/fbcap_policy.c"
CAPTURE_C = "src/rt/fbcap.c"
# The run recorder (#1273): sdl3vk.c hands it each recorded picture.
RECORDER_C = "src/rt/videorec.c"
SDL3VK_VAR = "$(SDL3VK_SRCS)"


def _supplies_capture(text: str) -> bool:
    """True when a Makefile statement links the capture policy, service AND recorder."""
    return SDL3VK_VAR in text or (FBCAP_C in text and CAPTURE_C in text and RECORDER_C in text)


def _capture_policy_offenders(lines: list[tuple[int, str]]) -> list[tuple[int, str]]:
    """Makefile statements that compile the sdl3vk backend without the capture policy.

    The live scan and its failing-before proof both run this one predicate.
    """
    return [(number, text) for number, text in lines
            if (SDL3VK_C in text or SDL3VK_VAR in text) and not _supplies_capture(text)]


def _logical_lines(makefile: str) -> list[tuple[int, str]]:
    """Join backslash continuations, dropping whole-line comments.

    Returns (1-based line number of the first physical line, joined text).
    """
    logical: list[tuple[int, str]] = []
    pending: list[str] = []
    start = 0
    for number, raw in enumerate(makefile.splitlines(), start=1):
        if not pending and raw.lstrip().startswith("#"):
            continue
        if not pending:
            start = number
        if raw.endswith("\\"):
            pending.append(raw[:-1])
            continue
        pending.append(raw)
        logical.append((start, " ".join(pending)))
        pending = []
    if pending:
        logical.append((start, " ".join(pending)))
    return logical


#: A link that names a response file (`@$(BUILD_DIR)/x.rsp`) and the `$(file >...)` statement
#: that writes it.
_RESPONSE_FILE_REF = re.compile(r"@\$\(BUILD_DIR\)/([\w.-]+\.rsp)")
_RESPONSE_FILE_WRITE = re.compile(r"^\$\(file >\$\(BUILD_DIR\)/([\w.-]+\.rsp),(.*)\)\s*$")


def _with_response_file_inputs(logical: list[tuple[int, str]]) -> list[tuple[int, str]]:
    """Each statement with the words of any response file it names appended.

    A link may take its object list from `@$(BUILD_DIR)/x.rsp`, which make writes from an
    earlier `$(file >$(BUILD_DIR)/x.rsp,<words>)` statement: a long BUILD_ROOT would push the
    list past the shell's line limit. The link's inputs are those words, so these scans read
    them as part of the link statement. The checks themselves are unchanged.

    A per-object selftest's link reads `@<folder>/link.rsp`, which its rule set's compile record
    writes from the objects of the set's inputs (tools/makefile_text.py, #4169). Its words are
    those inputs, with the variables that name them expanded as `_expanded` does: the inputs are
    a variable (`$(HLE_THREAD_SELFTEST_INPUTS)`), and the words it stands for are what the link
    links, `$(HLE_SRCS)` among them.
    """
    written: dict[str, str] = {}
    for _, text in logical:
        match = _RESPONSE_FILE_WRITE.match(text.strip())
        if match:
            written[match.group(1)] = match.group(2)
    joined = "\n".join(text for _, text in logical)
    selftest_rules = selftest_object_rules(joined)
    variables = _make_variables(joined) if selftest_rules else {}
    result: list[tuple[int, str]] = []
    for number, text in logical:
        operands = text.split()
        references = (_RESPONSE_FILE_REF.fullmatch(operand) for operand in operands)
        words = [written[match[1]] for match in references if match is not None and match[1] in written]
        words += [_expanded(rule.inputs, variables) for rule in selftest_rules if rule.response_file in operands]
        result.append((number, " ".join([text, *words])))
    return result


def _make_variables(makefile: str) -> dict[str, list[str]]:
    """Every ``NAME :=|?=|= value`` in ``makefile``, continuation lines joined, in order."""
    out: dict[str, list[str]] = {}
    for line in makefile.replace("\\\n", " ").splitlines():
        match = re.match(r"^([A-Za-z0-9_]+)\s*(?::=|\?=|=)\s*(.*)$", line)
        if match:
            out.setdefault(match.group(1), []).append(match.group(2))
    return out


def _expanded(text: str, variables: dict[str, list[str]], seen: frozenset[str] = frozenset()) -> str:
    """``text`` with the words of every plain ``$(NAME)`` in it appended, recursively.

    A recipe names the HLE sources through ``$(HLE_SRCS)`` (#307), so a check that looks for a
    source file by name in a link line has to see through the variable: matched against the raw
    text, it would skip every HLE link and pass on nothing. The first assignment of a name is
    used, as tools/test_android_build.py does.
    """
    words: list[str] = []
    for name in re.findall(r"\$\(([A-Za-z0-9_]+)\)", text):
        if name in seen or not variables.get(name):
            continue
        words.append(_expanded(variables[name][0], variables, seen | {name}))
    return " ".join([text, *words]) if words else text


def _compiled_lines(source: str, defined: frozenset[str]) -> list[str]:
    """The lines of a C *source* that a build with these macros *defined* compiles. A condition that
    asks more than whether macros are defined is not decided: both its sides are kept."""
    def holds(kind: str, condition: str) -> bool | None:
        if kind in ("ifdef", "ifndef"):
            return (condition.split()[0] in defined) == (kind == "ifdef")
        text = re.sub(r"defined\s*(?:\(\s*(\w+)\s*\)|(\w+))",
                      lambda match: str((match[1] or match[2]) in defined), condition)
        if re.sub(r"True|False|&&|\|\||!|[()\s]", "", text):
            return None
        return bool(eval(text.replace("&&", " and ").replace("||", " or ").replace("!", " not ").strip()))

    kept: list[str] = []
    # Per open conditional: whether this branch is compiled, and whether an earlier one surely was.
    stack: list[tuple[bool, bool]] = []
    for line in re.sub(r"\\\r?\n", " ", source).splitlines():
        directive = re.match(r"\s*#\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)", line)
        if directive is None:
            if all(compiled for compiled, _ in stack):
                kept.append(line)
            continue
        kind, condition = directive[1], re.sub(r"/\*.*?(?:\*/|$)", "", directive[2])
        if kind == "endif":
            stack.pop()
            continue
        taken = stack.pop()[1] if kind in ("elif", "else") else False
        now = True if kind == "else" else holds(kind, condition)
        stack.append((not taken and now is not False, taken or now is True))
    return kept


class Sdl3vkLinkDependencyTests(unittest.TestCase):
    """sdl3vk.c calls into fbcap_policy.c and the presenter-neutral capture
    service fbcap.c, so every recipe that compiles the backend must also supply
    both.  Issue #57 added the policy call sites and
    updated RT_SRCS plus gpu-capture-selftest, but not gpu-coherence-selftest
    or ge-replay -- both failed to link on `undefined reference to
    sr_fbcap_owner`.  --gc-sections does not save an omitting recipe, because
    ld resolves undefined symbols before discarding unreachable sections, and
    a link failure must never be mistaken for the legitimate exit-77 SKIP.
    """

    def setUp(self) -> None:
        self.makefile = read_makefile(ROOT)
        self.lines = _logical_lines(self.makefile)

    def test_policy_symbols_are_defined_where_the_makefile_says_they_are(self) -> None:
        source = (ROOT / "src" / "rt" / "fbcap_policy.c").read_text(encoding="utf-8")
        for symbol in ("sr_fbcap_owner", "sr_fbcap_path", "sr_fbcap_exit_status"):
            definition = re.compile(rf"^\w[\w \t*]*\b{symbol}\s*\(", re.MULTILINE)
            self.assertRegex(source, definition, msg=symbol)
        service = (ROOT / "src" / "rt" / "fbcap.c").read_text(encoding="utf-8")
        backend = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        called = sorted(set(re.findall(r"\b(sr_capture_\w+)\s*\(", backend)))
        self.assertNotEqual(called, [], "sdl3vk.c no longer calls the capture service")
        for symbol in called:
            definition = re.compile(rf"^\w[\w \t*]*\b{symbol}\s*\(", re.MULTILINE)
            self.assertRegex(service, definition, msg=symbol)

    def test_the_dialog_renderer_selftest_links_the_movie_upscaler(self) -> None:
        """#5115: gui.c calls the Anime4K pass (anime4k_create, _record, _stages_for, _destroy,
        _parse_movie_mode). Its present selftest stubs them, but its dialog renderer build defines
        no stubs, and SDL3VK_SRCS does not carry anime4k_pass.c, so the dialog selftest linked
        only where --gc-sections dropped every caller (Linux) and failed on Windows. Its own
        source list carries the pass, as RT_SRCS does."""
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        called = sorted(set(re.findall(r"\b(anime4k_\w+)\s*\(", gui)))
        self.assertIn("anime4k_create", called)
        dialog = gui[gui.index("#ifdef SR_GUI_DIALOG_RENDER_SELFTEST"):]
        dialog = dialog[:dialog.index("#elif defined(SR_GUI_PRESENT_SELFTEST)")]
        stubbed = [name for name in called if re.search(rf"^\w[\w \t*]*\b{name}\s*\([^;]*\{{", dialog, re.M)]
        sources = [text for _, text in self.lines if re.match(r"\s*HLE_DIALOG_RENDER_SOURCES\s*:?=", text)]
        self.assertEqual(len(sources), 1, sources)
        if len(stubbed) != len(called):
            self.assertIn("src/rt/gpu_sdl3vk/anime4k_pass.c", sources[0])
        pass_source = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "anime4k_pass.c").read_text(encoding="utf-8")
        for name in called:
            self.assertRegex(pass_source, rf"(?m)^\w[\w \t*]*\b{name}\s*\(", name)

    def test_the_dialog_renderer_selftest_has_every_renderer_call(self) -> None:
        """#6118: gui.c came to call gegpu_set_render_scale in a part the dialog renderer selftest
        compiles. That test links no ge_gpu.c, and only the present selftest had a stand-in, so it
        linked only where --gc-sections drops the caller (Linux) and failed on Windows."""
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        built = "\n".join(_compiled_lines(gui, frozenset({
            "SR_GUI_PRESENT_SELFTEST", "SR_GUI_DIALOG_RENDER_SELFTEST", "SR_SDL3VK", "_WIN32"})))
        built = re.sub(r"/\*.*?\*/", "", built, flags=re.S)
        called = sorted(set(re.findall(r"\b(gegpu_\w+)\s*\(", built)))
        self.assertIn("gegpu_set_render_scale", called)
        harness = (ROOT / "tests" / "native" / "hle_thread_selftest.c").read_text(encoding="utf-8")
        header = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "ge_gpu.h").read_text(encoding="utf-8")
        linked = f"{built}\n{harness}\n{header}"
        missing = [name for name in called
                   if not re.search(rf"^\w[\w \t*]*\b{name}\s*\([^;{{]*\{{", linked, re.MULTILINE)]
        self.assertEqual(missing, [], "gui.c calls these in the dialog renderer selftest's build, which has no body for them")
        # overlay_host.c is linked for its fonts and drawing, without the pages and the input reader.
        self.assertEqual(
            sorted(set(re.findall(r"\bnk_overlay_host_(?:open|opened_by_touch|event|draw|build|close)\s*\(", built))), [],
            "a menu's own calls need the pages, which that test does not link")

    def test_compiled_lines_follow_the_conditionals(self) -> None:
        text = ("#ifdef A\na\n#elif defined(B)\nb\n#else\nc\n#endif\n"
                "#if defined(A) && \\\n    !defined(B) /* note */\nd\n#endif\n#ifndef A\n#ifdef B\ne\n#endif\n#endif\n"
                "#if VERSION > 3\nf\n#else\ng\n#endif\n")
        for names, want in (({"A"}, "adfg"), ({"B"}, "befg"), (set(), "cfg"), ({"A", "B"}, "afg")):
            with self.subTest(names=names):
                self.assertEqual("".join(_compiled_lines(text, frozenset(names))), want)

    def test_sdl3vk_srcs_bundles_the_backend_with_its_policy(self) -> None:
        definitions = [
            text for _, text in self.lines if re.match(r"\s*SDL3VK_SRCS\s*:?=", text)
        ]
        self.assertEqual(len(definitions), 1, self.lines)
        self.assertIn(SDL3VK_C, definitions[0])
        self.assertIn(FBCAP_C, definitions[0])
        self.assertIn(CAPTURE_C, definitions[0])
        self.assertIn(RECORDER_C, definitions[0])

    def test_sdl3vk_srcs_carries_the_coroutine_thread_stack_call(self) -> None:
        """The event pump goes through sr_coro_call_on_thread_stack (Android JNI, #360)."""
        backend = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        self.assertIn("sr_coro_call_on_thread_stack(", backend)
        definitions = [
            text for _, text in self.lines if re.match(r"\s*SDL3VK_SRCS\s*:?=", text)
        ]
        self.assertEqual(len(definitions), 1, self.lines)
        self.assertIn("src/rt/sr_coro.c", definitions[0])

    def test_every_user_of_the_backend_also_supplies_the_capture_policy(self) -> None:
        backend_dir = ROOT / "src" / "rt" / "gpu_sdl3vk"
        # sdl3vk.c includes its self-tests, so their calls are part of the backend's link needs.
        backend = "".join(
            (backend_dir / name).read_text(encoding="utf-8")
            for name in ("sdl3vk.c", "sdl3vk_selftest.inc")
        )
        referenced = sorted(set(re.findall(r"\bsr_fbcap_\w+\s*\(", backend)))
        # Deliberately an assertion, not a skipTest. Skipping here would let the
        # guard retire itself: whoever removed the last sr_fbcap_* call would see
        # green, and the Makefile coupling this test protects would stop being
        # checked with nothing to say so. If the coupling really is gone, that is
        # a decision worth making explicitly -- delete this test in the same
        # commit that removes the calls.
        self.assertNotEqual(
            referenced,
            [],
            "sdl3vk.c no longer calls the fbcap policy, so this guard now "
            "protects nothing. Retire it deliberately (delete this test) rather "
            "than leaving it to pass vacuously.",
        )

        offenders = [f"Makefile:{number}: {text.strip()}"
                     for number, text in _capture_policy_offenders(self.lines)]
        self.assertEqual(
            offenders,
            [],
            "these Makefile statements compile "
            f"{SDL3VK_C} without {FBCAP_C} and {CAPTURE_C}; sdl3vk.c calls "
            f"{', '.join(s.rstrip('(').strip() for s in referenced)}, so the link "
            f"will fail. Use {SDL3VK_VAR}:\n" + "\n".join(offenders),
        )

    def test_the_guard_rejects_a_recipe_that_drops_the_policy(self) -> None:
        """Failing-before proof: the check must actually catch the #57 shape."""
        # Built by joining, not as one escaped literal: an inline "\\" next to an
        # escaped newline+tab reads as a UNC path to publish_audit's LOCAL_PATH rule.
        continuation = chr(92)
        regressed = _logical_lines(
            "\n".join(
                [
                    "gpu-coherence-selftest:",
                    "\t$(CC) -o out.exe harness.c " + continuation,
                    f"\t\t{SDL3VK_C} $(LIBS)",
                ]
            )
            + "\n"
        )
        self.assertEqual([number for number, _ in _capture_policy_offenders(regressed)], [2])
        # Supplying the policy without the capture service is the same link failure.
        policy_only = _logical_lines(
            f"ge-replay:\n\t$(CC) -o out.exe {SDL3VK_C} {FBCAP_C} $(LIBS)\n"
        )
        self.assertFalse(_supplies_capture(policy_only[1][1]))


#: The list of make targets whose runs create the presenter's window hidden, and the
#: target-specific line in mk/selftests.mk that gives them the default (#3342).
HIDDEN_WINDOW_LIST = "HIDDEN_WINDOW_TARGETS"
HIDDEN_WINDOW_DEFAULT = "$(HIDDEN_WINDOW_TARGETS): export SR_WINDOW_HIDDEN ?= 1"
_RULE_HEAD = re.compile(r"^(?P<targets>[^\s#=:][^=:]*?)\s*:(?![:=])(?P<prereqs>[^=]*)$")
_CONDITIONAL = re.compile(r"^(?:ifeq|ifneq|ifdef|ifndef|else|endif)\b")
_LINK_OUTPUT = re.compile(r"(?:^|\s)-o\s+\"?([^\s\";]+)")


def _make_rules(logical: list[tuple[int, str]]) -> list[tuple[int, list[str], str, str]]:
    """Every explicit rule: (line, targets, prerequisites, recipe).

    A rule head is a line that does not start with a tab and has one colon with no assignment
    after it, so `X := a:b` and `target: VAR = value` are not rules. Its recipe is every
    following tab-indented line, through conditionals, up to the next line that is neither
    indented nor blank.
    """
    rules: list[tuple[int, list[str], str, str]] = []
    current: tuple[int, list[str], str, list[str]] | None = None
    for number, text in logical:
        if text.startswith("\t"):
            if current is not None:
                current[3].append(text)
            continue
        if not text.strip() or (current is not None and _CONDITIONAL.match(text)):
            continue
        if current is not None:
            rules.append((current[0], current[1], current[2], "\n".join(current[3])))
            current = None
        head, _, inline = text.partition(";")
        match = _RULE_HEAD.match(head)
        if match:
            current = (number, match.group("targets").split(), match.group("prereqs"),
                       [inline] if inline else [])
    if current is not None:
        rules.append((current[0], current[1], current[2], "\n".join(current[3])))
    return rules


def _binary_path(word: str) -> bool:
    """True for a `-o` word that names one binary: a path or a make variable, not `$@` or `$$bin`."""
    return not word.startswith("$$") and "$@" not in word and (
        "/" in word or re.fullmatch(r"\$\([A-Za-z0-9_]+\)", word) is not None)


def _hidden_window_targets(makefile: str) -> set[str]:
    """The named make targets that build or run a binary linking the SDL3/Vulkan presenter.

    A rule links the presenter when its recipe, its variables expanded, names `$(SDL3VK_SRCS)`
    or names sdl3vk.c itself. A named target needs the hidden-window default when it links the
    presenter, or when its prerequisites or recipe name what such a rule makes: its target (a
    binary variable such as `$(GPU_COHERENCE_BIN)`, or a named target such as `ge-replay`) or
    a binary it writes with `-o`. The runtime's own sources (RT_SRCS) list sdl3vk.c without
    the bundle; a title or player run picks its presenter and window per route, so those runs
    are not counted here.
    """
    variables = _make_variables(makefile)
    rules = _make_rules(_logical_lines(makefile))

    def links(recipe: str) -> bool:
        return SDL3VK_VAR in _expanded(recipe, variables) or SDL3VK_C in recipe

    outputs: set[str] = set()
    named_linkers: set[str] = set()
    for _, targets, _, recipe in rules:
        if not links(recipe):
            continue
        for target in targets:
            if re.fullmatch(r"[A-Za-z0-9_+-][A-Za-z0-9_.+-]*", target):
                named_linkers.add(target)
            elif _binary_path(target):
                outputs.add(target)
        outputs.update(word for word in _LINK_OUTPUT.findall(recipe) if _binary_path(word))
    found: set[str] = set()
    for _, targets, prereqs, recipe in rules:
        named = [t for t in targets if re.fullmatch(r"[A-Za-z0-9_+-][A-Za-z0-9_.+-]*", t)]
        if not named:
            continue
        seen = _expanded(prereqs + " " + recipe, variables)
        if (links(recipe) or any(output in seen for output in outputs)
                or named_linkers.intersection(prereqs.split())):
            found.update(named)
    return found


def _listed_hidden_window_targets(makefile: str) -> list[str]:
    """The words of HIDDEN_WINDOW_TARGETS, which must have exactly one definition."""
    values = _make_variables(makefile).get(HIDDEN_WINDOW_LIST, [])
    if len(values) != 1:
        raise AssertionError(f"{HIDDEN_WINDOW_LIST} must be defined once, found {len(values)}")
    return values[0].split()


class GpuSelftestHiddenWindowTests(unittest.TestCase):
    """A GPU selftest run creates the presenter's window hidden unless asked otherwise (#3342).

    Every run of a binary that links the presenter opened a visible window on the desktop of
    the machine running the gate, many times a day. sdl3vk.c creates the same window hidden
    under SR_WINDOW_HIDDEN=1, so the make targets that run those binaries default to it, and
    `make SR_WINDOW_HIDDEN=0 <target>` or the variable in the environment still shows it.
    """

    def setUp(self) -> None:
        self.makefile = read_makefile(ROOT)

    def test_every_presenter_target_gets_the_hidden_default(self) -> None:
        found = _hidden_window_targets(self.makefile)
        listed = _listed_hidden_window_targets(self.makefile)
        self.assertEqual(len(listed), len(set(listed)), f"{HIDDEN_WINDOW_LIST} names a target twice")
        self.assertIn("gpu-coherence-selftest", found, "the scan no longer sees the coherence selftest")
        self.assertIn("gpu-selftest-status", found, "the scan no longer sees through GPU_SELFTEST_PREREQS")
        self.assertEqual(
            sorted(found - set(listed)), [],
            f"these targets run the SDL3/Vulkan presenter but are not in {HIDDEN_WINDOW_LIST}, "
            "so each run opens a visible window (mk/selftests.mk)")
        self.assertEqual(
            sorted(set(listed) - found), [],
            f"{HIDDEN_WINDOW_LIST} names targets that do not run the presenter (renamed or removed?)")
        lines = [text.strip() for _, text in _logical_lines(self.makefile)]
        self.assertEqual(lines.count(HIDDEN_WINDOW_DEFAULT), 1,
                         f"mk/selftests.mk must apply the default once: {HIDDEN_WINDOW_DEFAULT}")

    def test_the_scan_sees_a_target_dropped_from_the_list(self) -> None:
        """Failing-before proof: a presenter target missing from the list is reported."""
        listed = _listed_hidden_window_targets(self.makefile)
        for dropped in ("gpu-capture-selftest", "gpu-texscale-selftest", "ge-first-bad-draw-selftest"):
            with self.subTest(dropped=dropped):
                self.assertIn(dropped, listed)
                span = re.search(rf"(?m)^{HIDDEN_WINDOW_LIST} :=(?:.*\\\n)*.*$", self.makefile)
                assert span is not None
                definition = f"{HIDDEN_WINDOW_LIST} := " + " ".join(t for t in listed if t != dropped)
                regressed = self.makefile[:span.start()] + definition + self.makefile[span.end():]
                missing = _hidden_window_targets(regressed) - set(_listed_hidden_window_targets(regressed))
                self.assertEqual(missing, {dropped})

    def test_the_real_recipe_hands_its_child_the_default(self) -> None:
        """Drive gpu-selftest-status with a synthetic child (no Vulkan needed): it sees
        SR_WINDOW_HIDDEN=1 by default, 0 when the command line or the environment says 0, and a
        target outside the list sees no default at all."""
        make = shutil.which("mingw32-make") or shutil.which("make")
        if make is None:
            self.skipTest("GNU Make is required for the behavioural check")
        with tempfile.TemporaryDirectory(prefix="hidden_window_") as tmp:
            work = Path(tmp)
            child = work / "window_child.sh"
            child.write_text('#!/bin/sh\necho "child SR_WINDOW_HIDDEN=[${SR_WINDOW_HIDDEN-unset}]"\n',
                             encoding="utf-8", newline="\n")
            child.chmod(0o755)
            # A parent make's command line (MAKEFLAGS) or the caller's own setting would decide
            # the value; the default is what is under test.
            base_env = {k: v for k, v in os.environ.items()
                        if k.upper() not in ("SR_WINDOW_HIDDEN", "MAKEFLAGS", "MFLAGS", "MAKELEVEL")}

            def run(goal: str, *args: str, env_value: str | None = None) -> str:
                env = dict(base_env)
                if env_value is not None:
                    env["SR_WINDOW_HIDDEN"] = env_value
                proc = subprocess.run(
                    [make, "--no-print-directory",
                     "--eval", 'hidden-window-probe: ; @echo "child SR_WINDOW_HIDDEN=[$${SR_WINDOW_HIDDEN-unset}]"',
                     goal, f"GPU_SELFTEST_BINS={child.as_posix()}", "GPU_SELFTEST_PREREQS=",
                     f"BUILD_ROOT={(work / 'build').as_posix()}",
                     f"BUILD_DIR={(work / 'build').as_posix()}", *args],
                    cwd=ROOT, env=env, capture_output=True, text=True, timeout=300,
                )
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                seen: list[str] = re.findall(r"child SR_WINDOW_HIDDEN=\[([^\]]*)\]", proc.stdout)
                self.assertEqual(len(seen), 1, proc.stdout + proc.stderr)
                return seen[0]

            self.assertEqual(run("gpu-selftest-status"), "1", "the GPU selftest's window is not hidden by default")
            self.assertEqual(run("gpu-selftest-status", "SR_WINDOW_HIDDEN=0"), "0",
                             "make SR_WINDOW_HIDDEN=0 did not show the window")
            self.assertEqual(run("gpu-selftest-status", env_value="0"), "0",
                             "SR_WINDOW_HIDDEN=0 in the environment did not show the window")
            self.assertEqual(run("hidden-window-probe"), "unset",
                             "the hidden default leaked to a target outside the list (a player run)")


class FlightRecorderLinkDependencyTests(unittest.TestCase):
    """The synthetic media selftest includes mpeg.c, which inherits the
    production recorder declarations through recomp.h. The Makefile adds
    SR_FLIGHT_RECORDER_LINKED globally, so this host target must link the real
    recorder implementation just like the other runtime selftests do.
    """

    def test_psmf_media_selftest_links_the_recorder_implementation(self) -> None:
        makefile = read_makefile(ROOT)
        logical = _with_response_file_inputs(_logical_lines(makefile))
        selftest = (ROOT / "tests" / "native" / "psmf_media_selftest.c").read_text(encoding="utf-8")
        mpeg = (ROOT / "src" / "rt" / "mpeg.c").read_text(encoding="utf-8")
        recomp = (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")
        recorder = (ROOT / "src" / "rt" / "flight_recorder.c").read_text(encoding="utf-8")

        self.assertIn('#include "mpeg.c"', selftest)
        self.assertIn('#include "recomp.h"', mpeg)
        self.assertIn('#include "flight_recorder.h"', recomp)
        self.assertIn("override CFLAGS += -DSR_FLIGHT_RECORDER_LINKED", makefile)
        self.assertRegex(recorder, r"(?m)^int g_sr_watch_enabled_(storage);")
        self.assertRegex(recorder, r"(?m)^void sr_watch_store\s*\(")

        media_links = [
            (number, text)
            for number, text in logical
            if "psmf_media_selftest.exe" in text and _is_link_statement(text)
        ]
        self.assertEqual(len(media_links), 1, media_links)
        number, link = media_links[0]
        # The recipe either names the implementation or links the filtered
        # runtime object set, which carries flight_recorder.o unless the filter
        # removes it.
        supplied = "src/rt/flight_recorder.c" in link or (
            "$(PSMF_MEDIA_RUNTIME_OBJS)" in link
            and "flight_recorder.o" not in _psmf_media_filtered_out(makefile)
        )
        self.assertTrue(
            supplied,
            "Makefile:%d links psmf_media_selftest.exe with SR_FLIGHT_RECORDER_LINKED, "
            "but omits the implementation that defines sr_watch_store and "
            "g_sr_watch_enabled:\n%s" % (number, link.strip()),
        )

    def test_psmf_media_links_do_not_compile_audio_resample_twice(self) -> None:
        makefile = read_makefile(ROOT)
        logical = _with_response_file_inputs(_logical_lines(makefile))
        self.assertIn("src/rt/audio_resample.c", _rt_runtime_sources(makefile))
        self.assertNotIn("audio_resample.o", _psmf_media_filtered_out(makefile))
        for executable in (
            "psmf_media_selftest.exe",
            "psmf_media_selftest_csc_mutant.exe",
        ):
            with self.subTest(executable=executable):
                links = [
                    text for _number, text in logical
                    if executable in text and _is_link_statement(text)
                ]
                self.assertEqual(len(links), 1, links)
                self.assertNotIn("src/rt/audio_resample.c", links[0])
                self.assertIn("$(PSMF_MEDIA_RUNTIME_OBJS)", links[0])


def _psmf_media_filtered_out(makefile: str) -> str:
    """The objects PSMF_MEDIA_RUNTIME_OBJS removes from RT_OBJS (its filter-out list)."""
    match = re.search(
        r"(?m)^PSMF_MEDIA_RUNTIME_OBJS\s*:=\s*\$\(filter-out\s+([^,]*),\s*\$\(RT_OBJS\)\)",
        makefile,
    )
    assert match is not None, "PSMF_MEDIA_RUNTIME_OBJS must stay a filter-out of RT_OBJS"
    return match.group(1)


H264_BACKENDS = ("src/rt/h264_mf.c", "src/rt/h264_null.c")
H264_BACKEND_OBJECTS = ("h264_mf.o", "h264_null.o")
# The focused media link (#307) takes PSMF_MEDIA_RUNTIME_OBJS minus the src/core objects, which it
# links from the native-core set; _hle_link_supplies_h264_backends checks that derivation.
HLE_RUNTIME_BUNDLES = (
    "$(RT_SRCS)", "$(RT_OBJS)", "$(PSMF_MEDIA_RUNTIME_OBJS)", "$(PSMF_MEDIA_FOCUSED_OBJS)",
)


def _rt_runtime_sources(makefile: str) -> set[str]:
    """Return the source tokens in RT_SRCS, stopping before its derived object set."""
    match = re.search(r"(?ms)^RT_SRCS\s*:=\s*(.*?)^RT_OBJS\s*:=", makefile)
    assert match is not None, "RT_SRCS must remain the source of the runtime object set"
    return set(match.group(1).replace("\\\n", " ").split())


def _hle_link_supplies_h264_backends(link: str, makefile: str) -> bool:
    """Check direct sources or a runtime object bundle that retains both backends."""
    direct_sources = all(source in link for source in H264_BACKENDS)
    if direct_sources:
        return True

    bundles = [bundle for bundle in HLE_RUNTIME_BUNDLES if bundle in link]
    if not bundles:
        return False

    runtime_sources = _rt_runtime_sources(makefile)
    if not all(source in runtime_sources for source in H264_BACKENDS):
        return False

    if "$(PSMF_MEDIA_FOCUSED_OBJS)" in bundles:
        # Only a bundle built from the PSMF media object set, minus src/core objects, keeps the backends.
        derived = re.search(
            r"(?m)^PSMF_MEDIA_FOCUSED_RT_OBJS\s*:=\s*\$\(filter-out\s+\$\(PSMF_MEDIA_FOCUSED_CORE_RT\),"
            r"\s*\$\(PSMF_MEDIA_RUNTIME_OBJS\)\)",
            makefile,
        )
        if derived is None:
            return False
    if "$(PSMF_MEDIA_RUNTIME_OBJS)" in bundles or "$(PSMF_MEDIA_FOCUSED_OBJS)" in bundles:
        filtered_out = _psmf_media_filtered_out(makefile)
        if any(obj in filtered_out for obj in H264_BACKEND_OBJECTS):
            return False
    return True


def _hle_links(makefile: str) -> list[tuple[int, str]]:
    """(line, statement) for each Makefile link command that links a runtime HLE source."""
    logical = _with_response_file_inputs(_logical_lines(makefile))
    variables = _make_variables(makefile)
    return [
        (number, text)
        for number, text in logical
        if _is_link_statement(text)
        and any(source in _expanded(text, variables) for source in hle_sources.RUNTIME_HLE_SOURCES)
    ]


def _hle_link_h264_offenders(makefile: str) -> list[str]:
    """Find Makefile link commands that compile HLE without its PSMF backends."""
    hle_links = _hle_links(makefile)
    if not hle_links:
        return ["Makefile has no link command containing a runtime HLE source"]
    return [
        f"Makefile:{number}: {text.strip()}"
        for number, text in hle_links
        if not _hle_link_supplies_h264_backends(text, makefile)
    ]


class HlePsmfPlayerBackendLinkDependencyTests(unittest.TestCase):
    """HLE's registered PSMF player path calls the H.264 backend API."""

    def setUp(self) -> None:
        self.makefile = read_makefile(ROOT)

    def test_response_file_inputs_require_the_complete_operand(self) -> None:
        response = "@$(HLE_TITLE_SELFTEST_OBJ_DIR)/link.rsp"
        logical = _logical_lines(self.makefile)
        [(number, link)] = [
            (number, text) for number, text in logical
            if _is_link_statement(text) and "$(HLE_TITLE_SELFTEST_EXE)" in text
        ]
        self.assertIn(response, link.split())
        edited = link.replace(response, response + ".bak")
        statements = [(n, edited if n == number else text) for n, text in logical]
        self.assertEqual(dict(_with_response_file_inputs(statements))[number], edited)

        writer = "$(file >$(BUILD_DIR)/objects.rsp,src/rt/audio_resample.o)"
        other_link = "$(CC) -o output @$(BUILD_DIR)/objects.rsp.bak"
        self.assertEqual(_with_response_file_inputs([(1, writer), (2, other_link)])[1], (2, other_link))

    def test_runtime_sources_keep_both_h264_backends(self) -> None:
        sources = _rt_runtime_sources(self.makefile)
        expanded = _expanded(" ".join(sorted(sources)), _make_variables(self.makefile)).split()
        for source in hle_sources.RUNTIME_HLE_SOURCES:
            self.assertIn(source, expanded)
        for backend in H264_BACKENDS:
            self.assertIn(backend, sources)

    def test_every_hle_link_supplies_both_h264_backends(self) -> None:
        hle = hle_sources.text()
        self.assertIn("hle_register_psmf_player_handlers", hle)
        self.assertRegex(hle, r"\bsr_h264_create\s*\(")

        offenders = _hle_link_h264_offenders(self.makefile)
        self.assertEqual(
            offenders,
            [],
            "these Makefile link statements include the registered HLE player path "
            "without both H.264 backend sources (or a runtime bundle retaining them):\n"
            + "\n".join(offenders),
        )

    def test_guard_rejects_direct_and_filtered_out_backend_regressions(self) -> None:
        """The source guard catches both selftest link shapes that #616 repaired."""
        direct_pattern = "src/rt/h264_mf.c src/rt/h264_null.c"
        # The two production-HLE selftests spell the pair once, in the input list they share, and
        # link it through their response files (#4169), so count the links that name it.
        direct_links = [number for number, text in _hle_links(self.makefile) if direct_pattern in text]
        self.assertEqual(len(direct_links), 3)
        direct_regression = self.makefile.replace(direct_pattern, "")
        direct_offenders = _hle_link_h264_offenders(direct_regression)
        self.assertEqual([int(offender.split(":")[1]) for offender in direct_offenders], direct_links,
                         "all three direct HLE links must be guarded")

        filter_pattern = "$(BUILD_DIR)/psmf_producer.o,$(RT_OBJS)"
        self.assertEqual(self.makefile.count(filter_pattern), 1)
        filtered_regression = self.makefile.replace(
            filter_pattern,
            "$(BUILD_DIR)/psmf_producer.o $(BUILD_DIR)/h264_mf.o "
            "$(BUILD_DIR)/h264_null.o,$(RT_OBJS)",
        )
        filtered_offenders = _hle_link_h264_offenders(filtered_regression)
        self.assertEqual(len(filtered_offenders), 3, "all three PSMF media links must be guarded")


NESTED_FRAMES_C = "src/rt/nested_frames.c"
# Anything that already carries nested_frames.c: naming one of these is as good
# as naming the file, and a recipe should prefer them.
NESTED_FRAMES_BUNDLES = (
    NESTED_FRAMES_C,
    "$(RT_SRCS)",
    "$(RT_OBJS)",
    "$(PORTABLE_CORE_SRCS)",
    "$(PORTABLE_CORE_OBJS)",
    # RT_OBJS minus a fixed filter-out list; test_psmf_runtime_objs_keep_nested_frames
    # fails if that list ever removes nested_frames.o.
    "$(PSMF_MEDIA_RUNTIME_OBJS)",
)


def _nested_frame_callers() -> list[str]:
    """Translation units that need nested_frames.c at link time.

    Direct callers are found by reference, not by a hand-kept list, so a new
    call site is covered the day it is written.  Indirect ones are the files
    that #include a direct caller's .c wholesale -- the selftest fixtures do
    that to get white-box access, and they inherit its undefined symbols.
    """
    src = ROOT / "src" / "rt"
    call = re.compile(r"\bsr_nested_frame_\w+\s*\(")
    direct = []
    texts = {}
    for path in sorted([*src.rglob("*.c"), *(ROOT / "tests" / "native").glob("*.c")]):
        rel = path.relative_to(ROOT).as_posix()
        texts[rel] = path.read_text(encoding="utf-8", errors="replace")
        if rel == NESTED_FRAMES_C:
            continue
        if call.search(texts[rel]):
            direct.append(rel)
    indirect = []
    for rel, text in texts.items():
        if rel in direct or rel == NESTED_FRAMES_C:
            continue
        for caller in direct:
            if '#include "%s"' % Path(caller).name in text:
                indirect.append(rel)
                break
    return sorted(set(direct) | set(indirect))


def _is_link_statement(text: str) -> bool:
    """A link command, as opposed to a compile or a prerequisite list.

    Prerequisite lines name sources without ever running the linker, and the
    per-object rules compile with -c; neither needs the module's definitions.
    """
    if re.search(r"(?:^|\s)-c(?:\s|$)", text):
        return False
    return re.search(r"(?:^|\s)-o\s", text) is not None


class PortableCoreSourceSetTests(unittest.TestCase):
    """The hosted-Linux portable compile set is pinned and cannot silently shrink.

    ``make portable-core-objects`` (ci.yml, native_tools) is the only hosted
    proof that every PORTABLE_CORE_SRCS translation unit still compiles without
    Windows-only dependencies; the strict-C sweep contract in AGENTS.md sec. 9
    rides on the same set.  This test pins the set exactly: dropping (or
    silently reordering) an entry fails here, so no file can lose its Linux
    compile coverage without a deliberate, reviewed edit to this expectation.
    It also keeps the documented exclusions honest: the gpu_sdl3vk backend and
    the *_selftest mains are deliberately NOT in the set (SDL3 or Vulkan host
    dependencies; selftest mains, not library objects). sched.c is in it: the set
    is the runtime's no-SDL3 configuration, and the scheduler builds there without
    SDL3 (#3734; PortableCoreSdl3AuditTests).
    """

    EXPECTED_PORTABLE_SRCS = (
        "src/rt/recomp.c",
        "src/rt/flight_recorder.c",
        "src/rt/cpu_lle.c",
        "src/rt/domain_mode.c",
        "src/rt/nested_frames.c",
        "src/rt/stale_code.c",
        "src/rt/guest_interp.c",
        "src/rt/title_config.c",
        "src/rt/vfpu_tables.c",
        "src/rt/archive_vfs.c",
        "src/rt/debug.c",
        "src/rt/watchpoints_file.c",
        "src/rt/guest_printf.c",
        "src/rt/perf.c",
        "src/rt/vfpu_interp.c",
        "$(ISO_BACKEND_SRC)",
        "$(PGD_BACKEND_SRC)",
        "src/rt/mpeg.c",
        "$(PGF_BACKEND_SRC)",
        "src/rt/savedata.c",
        "src/rt/ge.c",
        "src/rt/ge_thread.c",
        "src/rt/h264_null.c",
        "src/rt/sr_coro.c",
        "src/rt/sched.c",
    )

    def test_portable_core_srcs_is_pinned(self):
        makefile = read_makefile(ROOT)
        match = re.search(
            r"^PORTABLE_CORE_SRCS :=((?:.*\\\n)*.*)$", makefile, re.MULTILINE
        )
        self.assertIsNotNone(match, "PORTABLE_CORE_SRCS missing from the Makefile")
        entries = tuple(match.group(1).replace("\\\n", " ").split())
        self.assertEqual(entries, self.EXPECTED_PORTABLE_SRCS)


class PortableCoreSdl3AuditTests(unittest.TestCase):
    """The no-SDL3 objects reach no SDL3 header, whether or not this host has SDL3 (#3734).

    The portable-core objects are the runtime's no-SDL3 configuration. Compiling them on a host
    with SDL3 installed passed while sched.c included SDL3 unconditionally, because the compiler
    found SDL3 in its default include path; every build on a host without SDL3 then stopped at
    sched.c. portable-core-objects now first runs portable-core-sdl3-audit, which has the
    preprocessor list every header each source reaches, found or not (-M -MG). These cases run
    the real Makefile, so they say the same on the hosted Python shards (no SDL3) and on a
    developer machine that has it."""

    def setUp(self) -> None:
        self.make = shutil.which("mingw32-make") or shutil.which("make")
        if not shutil.which("gcc"):
            self.skipTest("TOOLCHAIN_MISSING: gcc is required")
        if not self.make:
            self.skipTest("GNU Make is required")
        if os.name == "nt" and not shutil.which("sh"):
            self.skipTest("the audit recipe needs a POSIX sh on PATH (docs/SETUP.md, PATH order)")
        self.build_root = _scratch_build_root(self, "portable-core-sdl3")

    def _audit(self, *assignments: str) -> subprocess.CompletedProcess:
        return _run_scratch_make(
            cast(str, self.make), "CC=gcc", "GAME_NAME=probe", *assignments,
            "portable-core-sdl3-audit",
            build_root=self.build_root, log_dir=self.build_root.parent / "logs",
        )

    def test_the_no_sdl3_sources_reach_no_sdl3_header(self) -> None:
        self.assertRegex(read_makefile(ROOT),
                         r"(?m)^portable-core-objects: portable-core-sdl3-audit \$\(PORTABLE_CORE_OBJS\)$")
        proc = self._audit()
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        # $(ISO_BACKEND_SRC) is one entry that expands to the reader and its directory walk.
        iso_backend = re.search(r"(?m)^ISO_BACKEND_SRC := (.+)$", read_makefile(ROOT))
        if iso_backend is None:
            self.fail("the Makefile defines no ISO_BACKEND_SRC")
        count = len(PortableCoreSourceSetTests.EXPECTED_PORTABLE_SRCS) - 1 + len(iso_backend.group(1).split())
        self.assertIn(f"portable-core-sdl3-audit: PASS: {count} no-SDL3 sources reach no SDL3 header",
                      proc.stdout)

    def test_an_sdl3_include_fails_by_name_and_a_guarded_one_does_not(self) -> None:
        sources = self.build_root.parent / "sources"
        sources.mkdir(parents=True)
        reaches = sources / "reaches_sdl3.c"
        reaches.write_text("#include <SDL3/SDL_timer.h>\nint reaches_sdl3;\n", encoding="ascii")
        guarded = sources / "guarded_sdl3.c"
        guarded.write_text("#ifdef SR_SDL3VK\n#include <SDL3/SDL_timer.h>\n#endif\n"
                           "int guarded_sdl3;\n", encoding="ascii")
        proc = self._audit(f"PORTABLE_CORE_SDL3_AUDIT_SRCS={guarded.as_posix()} {reaches.as_posix()}")
        self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("portable-core-sdl3-audit: FAIL: these no-SDL3 sources reach an SDL3 header: "
                      f"{reaches.as_posix()}\n", proc.stderr)
        self.assertNotIn(guarded.as_posix(), proc.stderr)
        self.assertNotIn("fatal error", proc.stderr, "the audit must not depend on SDL3 being absent")

        proc = self._audit(f"PORTABLE_CORE_SDL3_AUDIT_SRCS={guarded.as_posix()}")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_a_test_for_installed_sdl3_fails_by_name_on_every_host(self) -> None:
        # Second reading of #3769: a source that includes SDL3 only where
        # `__has_include(<SDL3/...>)` finds it reaches no SDL3 header on a host without SDL3
        # and one on a host with it, so -M -MG alone answers differently on the two. The audit
        # names it on both, here in the source and in a header the source includes.
        sources = self.build_root.parent / "sources"
        sources.mkdir(parents=True)
        probe = ("#if defined(__has_include)\n#if __has_include(<SDL3/SDL_timer.h>)\n"
                 "#include <SDL3/SDL_timer.h>\n#endif\n#endif\n")
        direct = sources / "probes_sdl3.c"
        direct.write_text(probe + "int probes_sdl3;\n", encoding="ascii")
        (sources / "probes_sdl3.h").write_text(probe, encoding="ascii")
        indirect = sources / "includes_a_probe.c"
        indirect.write_text('#include "probes_sdl3.h"\nint includes_a_probe;\n', encoding="ascii")
        # Review of b4dc24520: on a host with SDL3 the two probes above take their #include, so
        # -M -MG names them even without the `__has_include` rule. A source that only tests for
        # SDL3 and never includes it reaches no SDL3 header on any host: only that rule names it.
        tests_only = sources / "tests_for_sdl3.c"
        tests_only.write_text("#if defined(__has_include)\n#if __has_include(<SDL3/SDL.h>)\n"
                              "#define TESTS_FOR_SDL3_FOUND 1\n#endif\n#endif\n"
                              "int tests_for_sdl3;\n", encoding="ascii")
        proc = self._audit("PORTABLE_CORE_SDL3_AUDIT_SRCS="
                           f"{direct.as_posix()} {indirect.as_posix()} {tests_only.as_posix()}")
        self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("portable-core-sdl3-audit: FAIL: these no-SDL3 sources reach an SDL3 header: "
                      f"{direct.as_posix()} {indirect.as_posix()} {tests_only.as_posix()}\n",
                      proc.stderr)

    def test_the_3ds_build_takes_its_clock_and_threads_from_sdl3(self) -> None:
        # Review of b4dc24520 (M4): the 3DS Lite build compiles SDL3 for the 3DS, so sched.c's
        # NK_HOST_THREADS must hold for __3DS__ as for SR_SDL3VK. No hosted leg builds lite-3ds,
        # so the preprocessor answers here: the headers sched.c reaches under each definition.
        def sdl3_headers(*defines: str) -> set[str]:
            proc = subprocess.run(
                ["gcc", "-std=c11", "-Isrc/rt", "-Isrc/core", *defines, "-M", "-MG", "src/rt/sched.c"],
                cwd=ROOT, capture_output=True, text=True, check=False)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            return {word.split("SDL3/", 1)[1] for word in proc.stdout.split() if "SDL3/" in word}

        wanted = {"SDL_mutex.h", "SDL_thread.h", "SDL_timer.h", "SDL_video.h"}
        self.assertLessEqual(wanted, sdl3_headers("-D__3DS__"), "the 3DS build lost NK_HOST_THREADS")
        self.assertLessEqual(wanted, sdl3_headers("-DSR_SDL3VK"))
        self.assertEqual(sdl3_headers(), set(), "the no-SDL3 configuration reaches SDL3")


class PortableCoreProfileTests(unittest.TestCase):
    """A portable-core object is rebuilt when its compiler or flags change, not only its source.

    The portability gate compiles these objects with PORTABLE_CORE_CFLAGS, which no runtime
    profile stamp covers; without a stamp of its own a rerun with other flags passed on the
    objects of the first run without compiling anything."""

    def setUp(self) -> None:
        self.make = shutil.which("mingw32-make") or shutil.which("make")
        if not shutil.which("gcc"):
            self.skipTest("TOOLCHAIN_MISSING: gcc is required")
        if not self.make:
            self.skipTest("GNU Make is required")
        self.build_root = _scratch_build_root(self, "portable-core-profile")
        self.object = (self.build_root / "probe" / "portable-core" / "sr_coro.o").as_posix()

    def _compiles(self, *assignments: str) -> bool:
        proc = _run_scratch_make(
            cast(str, self.make), "CC=gcc", "GAME_NAME=probe", *assignments, self.object,
            build_root=self.build_root, log_dir=self.build_root.parent / "logs",
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return "-c src/rt/sr_coro.c" in proc.stdout

    def test_changed_flags_rebuild_and_unchanged_flags_do_not(self) -> None:
        self.assertTrue(self._compiles())
        self.assertFalse(self._compiles(), "an unchanged profile recompiled the object")
        self.assertTrue(self._compiles("GE_FRONTEND_PROFILE=1"),
                        "a changed PORTABLE_CORE_CFLAGS reused the object built without it")
        self.assertFalse(self._compiles("GE_FRONTEND_PROFILE=1"))
        self.assertTrue(self._compiles(), "returning to the first flags reused the other object")


class BuildIdentityTests(unittest.TestCase):
    """SOURCE_DATE_EPOCH and the source commit reach the programs that embed them."""

    def setUp(self) -> None:
        self.make = shutil.which("mingw32-make") or shutil.which("make")
        if not self.make:
            self.skipTest("GNU Make is required")
        self.build_root = _scratch_build_root(self, "build-identity")

    def _probe(self, *assignments: str, root: Path | None = None) -> subprocess.CompletedProcess:
        return _run_scratch_make(
            cast(str, self.make), "GAME_NAME=probe", *assignments, "--eval",
            "nkprobe: ; @echo EPOCH=[$(SR_SOURCE_DATE_EPOCH)] PLAYER=[$(NK_PLAYER_BUILD_EPOCH)]"
            " COMMIT=[$(NK_PLAYER_BUILD_COMMIT)] STAMP=[$(notdir $(PLAYER_IDENTITY_STAMP))]",
            "nkprobe", build_root=root or self.build_root,
            log_dir=self.build_root.parent / "logs",
        )

    def test_a_command_line_source_date_epoch_is_accepted(self) -> None:
        # Make before 4.4 hands no exported variable to $(shell), so a check that read the
        # value back from the environment refused this valid value there.
        proc = self._probe("SOURCE_DATE_EPOCH=1700000000", "SR_SOURCE_COMMIT=0123456789abcdef")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("EPOCH=[1700000000] PLAYER=[1700000000] COMMIT=[0123456] "
                      "STAMP=[.player-identity-0123456-1700000000]", proc.stdout)

    def test_a_source_date_epoch_that_is_not_decimal_is_refused(self) -> None:
        values = ("17e8", "-1", "0x10", "12 34")
        # A scratch root per value, so the four Make parses overlap.
        runs = _concurrently(
            lambda case: self._probe(f"SOURCE_DATE_EPOCH={case[1]}",
                                     root=_job_root(self.build_root.parent, case[0])),
            list(enumerate(values)),
        )
        for value, run in zip(values, runs, strict=True):
            with self.subTest(value=value):
                proc = run.result()
                self.assertNotEqual(proc.returncode, 0, proc.stdout)
                self.assertIn("SOURCE_DATE_EPOCH must be a decimal Unix timestamp", proc.stderr)

    def test_the_player_and_its_ui_test_depend_on_their_identity_stamp(self) -> None:
        database = _run_scratch_make(
            cast(str, self.make), "-p", "-q", "GAME_NAME=probe", "SOURCE_DATE_EPOCH=1700000000",
            "SR_SOURCE_COMMIT=0123456789abcdef", "--eval", "nkprobe: ;", "nkprobe",
            build_root=self.build_root, log_dir=self.build_root.parent / "logs",
        ).stdout
        for exe in ("nakagawa_player", "nakagawa_player_ui_test"):
            with self.subTest(exe=exe):
                rules = [line for line in database.splitlines()
                         if re.match(rf"^\S*/{exe}(\.exe)?:(?!=)", line)]
                self.assertTrue(any("/.player-identity-0123456-1700000000" in line for line in rules),
                                f"{exe} does not relink when the commit or date it embeds changes")

    def test_a_commit_only_change_relinks_the_player_once(self) -> None:
        # Stand in for the two files left by a link. Ask for the real player goal:
        # requesting the missing stamp directly hides Make's .SECONDARY behavior.
        self.build_root.mkdir(parents=True, exist_ok=True)
        player = self.build_root / "nakagawa_player"
        stamp = self.build_root / ".player-identity-aaaaaaa-1700000000"
        stamp.touch()
        player.touch()

        def link_planned(commit: str) -> bool:
            proc = _run_scratch_make(
                cast(str, self.make), "-n", "-o", "player-vulkan-check", "-o", "sdl3-check",
                "GAME_NAME=probe", f"PLAYER_EXE={player.as_posix()}", "SOURCE_DATE_EPOCH=1700000000",
                f"SR_SOURCE_COMMIT={commit}", "player",
                build_root=self.build_root, log_dir=self.build_root.parent / "logs",
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            return f"@{self.build_root.as_posix()}/player-link.rsp" in proc.stdout

        self.assertFalse(link_planned("aaaaaaa1"), "the unchanged player would relink")
        self.assertTrue(link_planned("bbbbbbb2"), "the player would still report aaaaaaa")

    def test_the_identity_stamp_replaces_the_previous_one(self) -> None:
        for commit in ("aaaaaaa1", "bbbbbbb2"):
            stamp = self.build_root / f".player-identity-{commit[:7]}-1700000000"
            proc = _run_scratch_make(
                cast(str, self.make), "GAME_NAME=probe", "SOURCE_DATE_EPOCH=1700000000",
                f"SR_SOURCE_COMMIT={commit}", stamp.as_posix(),
                build_root=self.build_root, log_dir=self.build_root.parent / "logs",
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(sorted(p.name for p in self.build_root.glob(".player-identity-*")),
                         [".player-identity-bbbbbbb-1700000000"])


class H264WrapperWarningTests(unittest.TestCase):
    """nk_h264_api.c is project-authored (src/rt/h264_ffmpeg_sub/PROVENANCE.md), so it compiles
    under the project warning set; only the imported FFmpeg units take -w."""

    def test_only_the_imported_units_are_compiled_with_w(self) -> None:
        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            self.skipTest("GNU Make is required")
        build_root = _scratch_build_root(self, "h264-warnings")
        commands = {}
        stems = ("nk_h264_api", "libavutil/log2_tab")
        runs = _concurrently(
            lambda case: _run_scratch_make(
                make, "-n", "CC=gcc", "GAME_NAME=probe", "H264_FFMPEG=1",
                (_job_root(build_root.parent, case[0]) / "probe"
                 / f"h264sub_{case[1]}.o").as_posix(),
                build_root=_job_root(build_root.parent, case[0]), log_dir=build_root.parent / "logs",
            ),
            list(enumerate(stems)),
        )
        for stem, run in zip(stems, runs, strict=True):
            proc = run.result()
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            line = next((text for text in proc.stdout.splitlines()
                         if f"-c src/rt/h264_ffmpeg_sub/{stem}.c" in text), "")
            self.assertTrue(line, proc.stdout)
            commands[stem] = line.split()
        self.assertNotIn("-w", commands["nk_h264_api"], "the authored wrapper's warnings are off")
        self.assertIn("-Wall", commands["nk_h264_api"])
        self.assertIn("-w", commands["libavutil/log2_tab"])
        for flag in ("-std=c11", "-DHAVE_AV_CONFIG_H", "-include"):
            self.assertIn(flag, commands["nk_h264_api"])


class LibchdrHeaderDependencyTests(unittest.TestCase):
    """A header-only change to libchdr (a re-pin or a local delta of chd.h) rebuilds the archive
    and the programs that compile nk_disc_chd.c against it, instead of linking objects built
    against the old chd_header layout."""

    HEADER = "third_party/libchdr/include/libchdr/chd.h"

    def setUp(self) -> None:
        self.make = shutil.which("mingw32-make") or shutil.which("make")
        if not shutil.which("gcc"):
            self.skipTest("TOOLCHAIN_MISSING: gcc is required")
        if not self.make:
            self.skipTest("GNU Make is required")
        self.build_root = _scratch_build_root(self, "libchdr-headers")

    def _make(self, *arguments: str) -> subprocess.CompletedProcess:
        return _run_scratch_make(
            cast(str, self.make), "CC=gcc", "GAME_NAME=probe", *arguments,
            build_root=self.build_root, log_dir=self.build_root.parent / "logs",
        )

    def test_a_libchdr_object_is_rebuilt_when_a_header_it_read_changes(self) -> None:
        obj = (self.build_root / "libchdr" / "libchdr_chd.o").as_posix()
        built = self._make(obj)
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        # libchdr_chd.c includes "../include/libchdr/chd.h", so the dependency file names the
        # header in that spelling; -W must use the same name to pretend it is newer, which it
        # does without touching the checkout's file.
        depfile = Path(obj).with_suffix(".d")
        self.assertTrue(depfile.is_file(), "the libchdr object recorded no header dependencies")
        spelled = [word for word in depfile.read_text(encoding="utf-8").split()
                   if word.endswith("include/libchdr/chd.h")]
        self.assertTrue(spelled, depfile.read_text(encoding="utf-8"))
        what_if = self._make("-n", f"-W{spelled[0]}", obj)
        self.assertEqual(what_if.returncode, 0, what_if.stdout + what_if.stderr)
        self.assertIn("-c third_party/libchdr/src/libchdr_chd.c", what_if.stdout,
                      "a changed chd.h left the object built against the old header")

    def test_the_programs_that_compile_the_chd_backend_list_libchdr_headers(self) -> None:
        database = self._make("-p", "-q", "--eval", "nkprobe: ;", "nkprobe")
        for exe in ("nakagawa_player", "nakagawa_player_ui_test"):
            with self.subTest(exe=exe):
                rules = [line for line in database.stdout.splitlines()
                         if re.match(rf"^\S*/{exe}(\.exe)?:(?!=)", line)]
                self.assertTrue(rules, f"no rule for {exe} in the database")
                self.assertTrue(any(self.HEADER in line for line in rules),
                                f"{exe} does not depend on {self.HEADER}")


def _link_defines_nested_frame_stubs(text: str) -> bool:
    """True when a source named on the link line defines the nested-frame API itself.

    A self-contained selftest (psmf_media_selftest.c) supplies its own stubs, and
    linking nested_frames.c as well would be a duplicate definition.
    """
    definition = re.compile(r"^\w[\w \t*]*\bsr_nested_frame_acquire\s*\(", re.MULTILINE)
    for token in re.findall(r"src/[\w/.-]+\.c", text):
        path = ROOT / token
        if token != NESTED_FRAMES_C and path.is_file() and definition.search(
                path.read_text(encoding="utf-8")):
            return True
    return False


def _nested_frame_link_offenders(
    lines: list[tuple[int, str]], variables: dict[str, list[str]], callers: list[str],
) -> tuple[list[tuple[int, str]], list[int]]:
    """(offenders, checked) for the nested-frames link guard.

    A link statement is checked when its text, with $(VARS) expanded, names a caller;
    it offends unless it names a bundle carrying nested_frames.c or links a source
    that defines the nested-frame API itself. The live scan and its failing-before
    proof both run this one predicate.
    """
    offenders: list[tuple[int, str]] = []
    checked: list[int] = []
    for number, raw in lines:
        if not _is_link_statement(raw):
            continue
        text = _expanded(raw, variables)
        if not any(caller in text for caller in callers):
            continue
        checked.append(number)
        if any(bundle in text for bundle in NESTED_FRAMES_BUNDLES):
            continue
        if _link_defines_nested_frame_stubs(text):
            continue
        offenders.append((number, text))
    return offenders, checked


class NestedFramesLinkDependencyTests(unittest.TestCase):
    """hle.c, mpeg.c and sched.c call into nested_frames.c, so every recipe that
    links one of them must also supply it.  This is the same failure shape as
    the sdl3vk/fbcap guard above: the first version of the module updated
    RT_SRCS, PORTABLE_CORE_SRCS and the three hle.c selftest recipes but not
    sched-selftest, which failed to link on `undefined reference to
    sr_nested_frame_release_owner`.
    """

    def setUp(self) -> None:
        self.makefile = read_makefile(ROOT)
        self.lines = _with_response_file_inputs(_logical_lines(self.makefile))

    def test_module_defines_the_symbols_its_callers_use(self) -> None:
        module = (ROOT / NESTED_FRAMES_C).read_text(encoding="utf-8")
        for symbol in ("sr_nested_frame_acquire", "sr_nested_frame_release",
                       "sr_nested_frame_release_owner", "sr_nested_frame_release_all"):
            definition = re.compile(rf"^\w[\w \t*]*\b{symbol}\s*\(", re.MULTILINE)
            self.assertRegex(module, definition, msg=symbol)

    def test_the_caller_set_is_discovered_not_assumed(self) -> None:
        callers = _nested_frame_callers()
        for expected in ("src/rt/mpeg.c", "src/rt/sched.c"):
            self.assertIn(expected, callers)
        self.assertTrue(set(callers) & set(hle_sources.RUNTIME_HLE_SOURCES), "no runtime HLE source is a caller")

    def test_psmf_runtime_objs_keep_nested_frames(self) -> None:
        removed = _psmf_media_filtered_out(self.makefile)
        self.assertNotIn("nested_frames.o", removed)
        self.assertIn("src/rt/nested_frames.c", self.makefile.split("RT_SRCS    :=", 1)[1])

    def test_every_link_of_a_caller_also_supplies_the_module(self) -> None:
        offenders, checked = _nested_frame_link_offenders(
            self.lines, _make_variables(self.makefile), _nested_frame_callers())
        offender_lines = [f"Makefile:{number}: {text.strip()}" for number, text in offenders]
        self.assertEqual(
            offender_lines,
            [],
            "these Makefile link statements use a nested-frame caller without "
            f"{NESTED_FRAMES_C}; the link will fail with undefined references to "
            "sr_nested_frame_*:\n" + "\n".join(offender_lines),
        )
        # The HLE sources reach the link lines through $(HLE_SRCS) (#307); a scan that cannot
        # see through it would skip every HLE selftest link and still pass.
        hle_links = [number for number, raw in self.lines
                     if _is_link_statement(raw) and "$(HLE_SRCS)" in raw]
        self.assertGreaterEqual(len(hle_links), 5, "the HLE selftest links name $(HLE_SRCS)")
        self.assertEqual(sorted(set(hle_links) - set(checked)), [],
                         "HLE links the nested-frame scan did not check")

    def test_the_guard_rejects_a_recipe_that_drops_the_module(self) -> None:
        """Failing-before proof: the check must catch the sched-selftest shape."""
        continuation = chr(92)
        regressed = _logical_lines(
            "\n".join(
                [
                    "sched-selftest-one:",
                    "\t$(CC) $(CFLAGS) $(LDFLAGS) -o out.exe " + continuation,
                    "\t\ttests/native/sched_selftest.c src/rt/sr_coro.c $(LIBS)",
                ]
            )
            + "\n"
        )
        offenders, checked = _nested_frame_link_offenders(
            regressed, _make_variables(self.makefile), _nested_frame_callers())
        self.assertEqual([number for number, _ in offenders], [2])
        self.assertEqual(checked, [2])

    def test_a_compile_only_rule_is_not_flagged(self) -> None:
        """The per-object rule for a caller compiles with -c and links nothing."""
        self.assertFalse(_is_link_statement(
            "\t$(CC) $(CFLAGS) $(DEPFLAGS) -c src/rt/hle.c -o $(BUILD_DIR)/hle.o"))
        self.assertFalse(_is_link_statement(
            "$(BUILD_DIR)/hle.o: src/rt/hle.c src/rt/asset_index.h"))


def _atrac3p_rule_mkdir_offenders(makefile: str) -> tuple[int, list[str]]:
    """(rules found, offenders): every `mkdir -p` in an atrac3p_%.o rule's header or recipe.

    A rule's recipe is the tab-indented logical lines after its header, up to the next
    line that is neither a recipe line nor blank.
    """
    rules = 0
    offenders: list[str] = []
    in_rule = False
    for number, text in _logical_lines(makefile):
        if text.startswith("\t") and in_rule:
            pass
        elif not text.strip() and in_rule:
            continue
        else:
            in_rule = "atrac3p_%.o:" in text
            if not in_rule:
                continue
            rules += 1
        if "mkdir -p" in text:
            offenders.append(f"Makefile:{number}: {text.strip()}")
    return rules, offenders


class Atrac3pBuildPortabilityTests(unittest.TestCase):
    def setUp(self) -> None:
        self.makefile = read_makefile(ROOT)
        self.make = shutil.which("mingw32-make") or shutil.which("make")

    def test_makefile_does_not_contain_per_recipe_mkdir_in_atrac3p_rule(self) -> None:
        rules, offenders = _atrac3p_rule_mkdir_offenders(self.makefile)
        self.assertGreaterEqual(rules, 1, "no atrac3p_%.o rule found; the check would pass on nothing")
        self.assertEqual(
            offenders, [],
            "the atrac3p rule runs a per-recipe 'mkdir -p', which fails in cmd.exe when sh is absent:\n"
            + "\n".join(offenders),
        )

    def test_the_mkdir_check_sees_the_rule_recipe_lines(self) -> None:
        """Failing-before proof: a `mkdir -p` recipe line under the header is reported."""
        regressed = (
            "$(BUILD_DIR)/atrac3p_%.o: src/rt/atrac3p/%.c src/rt/recomp.h\n"
            "\t@echo compiling\n"
            "\n"
            "\tmkdir -p $(@D)\n"
            "\t$(CC) -c $< -o $@\n"
            "other: x\n"
            "\tmkdir -p elsewhere\n"
        )
        rules, offenders = _atrac3p_rule_mkdir_offenders(regressed)
        self.assertEqual(rules, 1)
        self.assertEqual(len(offenders), 1, offenders)
        self.assertIn("Makefile:4:", offenders[0])

    def test_makefile_defines_atrac3p_obj_dirs_up_front(self) -> None:
        self.assertIn("ATRAC3P_OBJ_DIRS :=", self.makefile)

    def test_atrac3p_nested_object_directories_build_clean_and_parallel(self) -> None:
        if not self.make:
            self.skipTest("GNU Make is required")
        with tempfile.TemporaryDirectory(prefix="nakagawa-atrac3p-build-") as temp_dir:
            build_dir = Path(temp_dir) / "build_atrac3p"
            self.assertFalse(build_dir.exists())

            # 1. Clean serial build for atrac3p-objects
            proc = subprocess.run(
                [self.make, "--no-print-directory", f"BUILD_DIR={build_dir.as_posix()}",
                 f"BUILD_ROOT={Path(temp_dir).as_posix()}", "atrac3p-objects"],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(
                proc.returncode,
                0,
                f"make atrac3p-objects failed ({proc.returncode}):\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )

            # Verify nested directories were created
            codec_dir = build_dir / "atrac3p_libavcodec"
            util_dir = build_dir / "atrac3p_libavutil"
            self.assertTrue(codec_dir.is_dir(), f"{codec_dir} was not created")
            self.assertTrue(util_dir.is_dir(), f"{util_dir} was not created")
            self.assertTrue(any(codec_dir.glob("*.o")), f"No .o files in {codec_dir}")
            self.assertTrue(any(util_dir.glob("*.o")), f"No .o files in {util_dir}")

            # 2. Idempotent second build
            proc_idem = subprocess.run(
                [self.make, "--no-print-directory", f"BUILD_DIR={build_dir.as_posix()}",
                 f"BUILD_ROOT={Path(temp_dir).as_posix()}", "atrac3p-objects"],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(
                proc_idem.returncode,
                0,
                f"idempotent make failed:\n{proc_idem.stdout}\n{proc_idem.stderr}",
            )

            # 3. Clean parallel build (-j4)
            shutil.rmtree(build_dir)
            proc_par = subprocess.run(
                [self.make, "-j4", "--no-print-directory", f"BUILD_DIR={build_dir.as_posix()}",
                 f"BUILD_ROOT={Path(temp_dir).as_posix()}", "atrac3p-objects"],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(
                proc_par.returncode,
                0,
                f"parallel make failed:\n{proc_par.stdout}\n{proc_par.stderr}",
            )
            self.assertTrue(codec_dir.is_dir())
            self.assertTrue(util_dir.is_dir())


class OptimizationProfileContractTests(unittest.TestCase):
    """Contract tests for HST and generic optimization defaults and profile manifests."""

    def setUp(self) -> None:
        self.make = shutil.which("mingw32-make") or shutil.which("make")
        if not self.make:
            self.skipTest("GNU Make is required")
        self.temp = tempfile.TemporaryDirectory(prefix="nakagawa-opt-profile-")
        self.build_dir = Path(self.temp.name) / "build"

    def tearDown(self) -> None:
        self.temp.cleanup()

    def run_compiler_infos(self, *argument_sets: tuple[str, ...]) -> list[dict[str, str]]:
        """``run_compiler_info`` for each argument set, the Make parses overlapping.

        Each probe gets a BUILD_DIR and BUILD_ROOT of its own, so no two parses write one root.
        """
        runs = _concurrently(
            lambda case: self.run_compiler_info(*case[1], root=_job_root(self.build_dir, case[0])),
            list(enumerate(argument_sets)),
        )
        return [run.result() for run in runs]

    def run_compiler_info(self, *extra_args: str, root: Path | None = None) -> dict[str, str]:
        root = root or self.build_dir
        cmd = [
            self.make,
            "--no-print-directory",
            f"BUILD_DIR={root.as_posix()}",
            f"BUILD_ROOT={root.as_posix()}",
            "compiler-info",
            *extra_args,
        ]
        proc = subprocess.run(
            cast(list[str], cmd),
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(
            proc.returncode,
            0,
            f"make compiler-info failed ({proc.returncode}):\n{proc.stdout}\n{proc.stderr}",
        )
        info: dict[str, str] = {}
        for line in proc.stdout.splitlines():
            if "=" in line:
                key, val = line.split("=", 1)
                info[key.strip()] = val.strip()
        return info

    def test_generic_game_implicit_defaults_remain_o0_o0(self) -> None:
        info_default, info_other = self.run_compiler_infos((), ("GAME_NAME=othergame",))
        self.assertEqual(info_default.get("RUNTIME_OPT"), "-O0")
        self.assertEqual(info_default.get("RECOMP_OPT"), "-O0")
        self.assertTrue(info_default.get("CFLAGS", "").startswith("-O0 "), info_default.get("CFLAGS"))
        self.assertTrue(info_default.get("RECOMP_FLAGS", "").startswith("-O0 "), info_default.get("RECOMP_FLAGS"))

        self.assertEqual(info_other.get("RUNTIME_OPT"), "-O0")
        self.assertEqual(info_other.get("RECOMP_OPT"), "-O0")
        self.assertTrue(info_other.get("CFLAGS", "").startswith("-O0 "), info_other.get("CFLAGS"))
        self.assertTrue(info_other.get("RECOMP_FLAGS", "").startswith("-O0 "), info_other.get("RECOMP_FLAGS"))

    def test_gcc_only_generated_code_flag_is_not_passed_to_clang(self) -> None:
        # #317: Clang refuses -ftrack-macro-expansion=0, so the generated-code flags carry it only
        # for GCC. GCC's flags are unchanged. A launcher in front of the compiler, as in
        # CC="ccache clang", changes nothing; env stands in for it here.
        has_clang = shutil.which("clang") is not None
        launchers = ("", "env ") if shutil.which("env") else ("",)
        compilers = [launcher + name for launcher in launchers
                     for name in ("gcc", *(("clang",) if has_clang else ()))]
        infos = self.run_compiler_infos(*((f"CC={compiler}",) for compiler in compilers))
        for compiler, info in zip(compilers, infos, strict=True):
            with self.subTest(CC=compiler):
                flags = info.get("RECOMP_FLAGS", "").split()
                self.assertEqual("-ftrack-macro-expansion=0" in flags, compiler.endswith("gcc"), flags)
                self.assertIn("-fno-var-tracking", flags)
        if not has_clang:
            self.skipTest("clang is not on PATH")

    def test_hst_name_does_not_change_generic_optimization_defaults(self) -> None:
        info = self.run_compiler_info("GAME_NAME=hst")
        self.assertEqual(info.get("RUNTIME_OPT"), "-O0")
        self.assertEqual(info.get("RECOMP_OPT"), "-O0")
        self.assertTrue(info.get("CFLAGS", "").startswith("-O0 "), info.get("CFLAGS"))
        self.assertTrue(info.get("RECOMP_FLAGS", "").startswith("-O0 "), info.get("RECOMP_FLAGS"))

    def test_explicit_hst_overrides_still_win(self) -> None:
        info, info_custom = self.run_compiler_infos(
            ("GAME_NAME=hst", "RUNTIME_OPT=-O0", "RECOMP_OPT=-O0"),
            ("GAME_NAME=hst", "RUNTIME_OPT=-O1", "RECOMP_OPT=-O2"),
        )
        self.assertEqual(info.get("RUNTIME_OPT"), "-O0")
        self.assertEqual(info.get("RECOMP_OPT"), "-O0")
        self.assertTrue(info.get("CFLAGS", "").startswith("-O0 "), info.get("CFLAGS"))
        self.assertTrue(info.get("RECOMP_FLAGS", "").startswith("-O0 "), info.get("RECOMP_FLAGS"))

        self.assertEqual(info_custom.get("RUNTIME_OPT"), "-O1")
        self.assertEqual(info_custom.get("RECOMP_OPT"), "-O2")
        self.assertTrue(info_custom.get("CFLAGS", "").startswith("-O1 "), info_custom.get("CFLAGS"))
        self.assertTrue(info_custom.get("RECOMP_FLAGS", "").startswith("-O2 "), info_custom.get("RECOMP_FLAGS"))

    def test_build_profile_manifests_record_effective_flags(self) -> None:
        # Three independent compiler-info runs, each under a BUILD_ROOT of its own so the
        # parses overlap; each leaves its manifests in its own BUILD_DIR.
        scenarios = {
            "hst_default": ("GAME_NAME=hst", "RUNTIME_OPT=-O2", "RECOMP_OPT=-O1"),
            "generic_default": ("GAME_NAME=mygame",),
            "hst_override": ("GAME_NAME=hst", "RUNTIME_OPT=-O0", "RECOMP_OPT=-O0"),
        }
        dirs = {name: _job_root(self.build_dir, name) / name for name in scenarios}
        runs = _concurrently(
            lambda name: subprocess.run(
                [
                    cast(str, self.make),
                    "--no-print-directory",
                    f"BUILD_DIR={dirs[name].as_posix()}",
                    f"BUILD_ROOT={_job_root(self.build_dir, name).as_posix()}",
                    *scenarios[name],
                    "compiler-info",
                ],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=True,
            ),
            list(scenarios),
        )
        for run in runs:
            run.result()

        def manifests(name: str) -> tuple[list[str], list[str]]:
            runtime = json.loads((dirs[name] / "runtime_profile.json").read_text(encoding="utf-8"))
            recomp = json.loads((dirs[name] / "recomp_profile.json").read_text(encoding="utf-8"))
            return runtime["sections"]["runtime"]["entries"], recomp["sections"]["generated"]["entries"]

        runtime_entries, recomp_entries = manifests("hst_default")
        self.assertTrue(any(e.startswith("CFLAGS=-O2 ") for e in runtime_entries), runtime_entries)
        self.assertTrue(any(e.startswith("RECOMP_FLAGS=-O1 ") for e in recomp_entries), recomp_entries)

        runtime_generic, recomp_generic = manifests("generic_default")
        self.assertTrue(any(e.startswith("CFLAGS=-O0 ") for e in runtime_generic))
        self.assertTrue(any(e.startswith("RECOMP_FLAGS=-O0 ") for e in recomp_generic))

        runtime_override, recomp_override = manifests("hst_override")
        self.assertTrue(any(e.startswith("CFLAGS=-O0 ") for e in runtime_override))
        self.assertTrue(any(e.startswith("RECOMP_FLAGS=-O0 ") for e in recomp_override))

    def test_private_hst_profile_values_are_supplied_by_the_manifest_adapter(self) -> None:
        adapter = (ROOT / "tools" / "title_manager_plan.ps1").read_text(encoding="utf-8")
        manager = (ROOT / "tools" / "nk_manager.ps1").read_text(encoding="utf-8-sig")
        self.assertIn('"RUNTIME_OPT=-O2"', adapter)
        self.assertIn('"RECOMP_OPT=-O1"', adapter)
        self.assertNotIn("HST_EXTRA_SPANS", adapter)
        self.assertIn("$boundPlan.Environment.TITLE_EXTRA_SPANS", manager)

    def test_profile_hashes_and_stamps_change_when_optimization_values_change(self) -> None:
        cc = os.environ.get("CC", "gcc")
        payload_o0 = build_profile.profile_payload(cc, ["CFLAGS=-O0 -Wall", "GE_CFLAGS=-O2"])
        payload_o2 = build_profile.profile_payload(cc, ["CFLAGS=-O2 -Wall", "GE_CFLAGS=-O2"])
        hash_o0 = build_profile.profile_hash(payload_o0)
        hash_o2 = build_profile.profile_hash(payload_o2)
        self.assertNotEqual(hash_o0, hash_o2)

        recomp_o0 = build_profile.profile_payload(cc, ["RECOMP_FLAGS=-O0 -w", "TRACE=0"])
        recomp_o1 = build_profile.profile_payload(cc, ["RECOMP_FLAGS=-O1 -w", "TRACE=0"])
        self.assertNotEqual(build_profile.profile_hash(recomp_o0), build_profile.profile_hash(recomp_o1))

        stamp_o0 = self.build_dir / f".runtime-profile-{hash_o0}"
        stamp_o2 = self.build_dir / f".runtime-profile-{hash_o2}"

        build_profile.activate_stamp(stamp_o0, ".runtime-profile-*", hash_o0)
        self.assertTrue(stamp_o0.is_file())
        self.assertFalse(stamp_o2.exists())

        build_profile.activate_stamp(stamp_o2, ".runtime-profile-*", hash_o2)
        self.assertTrue(stamp_o2.is_file())
        self.assertFalse(stamp_o0.exists())


class CodegenProfileTransportTests(unittest.TestCase):
    """The codegen profile names every guest module (EXTRA_ELF_ARGS). A title with a
    hundred modules under a long private path must still get a profile: the entries
    travel in the environment, never on a command line a shell truncates."""

    def setUp(self) -> None:
        self.make = shutil.which("mingw32-make") or shutil.which("make")
        if not self.make:
            self.skipTest("GNU Make is required")
        self.temp = tempfile.TemporaryDirectory(prefix="nakagawa-codegen-profile-")
        self.addCleanup(self.temp.cleanup)

    def _profile_hash(self, modules: list[str], root: Path | None = None, **extra: str) -> str:
        assignments = [f"{key}={value}" for key, value in extra.items()]
        root = root or Path(self.temp.name)
        completed = subprocess.run(
            [cast(str, self.make), "--no-print-directory", "GAME_NAME=probe",
             f"BUILD_ROOT={root.as_posix()}",
            f"BUILD_DIR={root.as_posix()}",
             f"GAME_EXTRA_ELFS={' '.join(modules)}", *assignments,
             "--eval", "nkprobe: ; @echo CODEGEN_PROFILE_HASH=$(CODEGEN_PROFILE_HASH)",
             "nkprobe"],
            cwd=ROOT, capture_output=True, text=True, check=False,
        )
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        line = next((text for text in completed.stdout.splitlines()
                     if text.startswith("CODEGEN_PROFILE_HASH=")), "")
        return line.partition("=")[2]

    def test_many_long_module_paths_still_produce_a_profile(self) -> None:
        modules = [
            "C:/path/to/a-rather-long-user-data-directory/work/0123456789abcdef/"
            f"user-data/modules/module_{index:03d}.prx@runtime"
            for index in range(200)
        ]
        self.assertGreater(len(" ".join(modules)), 16384)
        # The two Make parses overlap, each under a root of its own.
        full, shorter = _concurrently(
            lambda case: self._profile_hash(case[1], _job_root(Path(self.temp.name), case[0])),
            [("all", modules), ("short", modules[:-1])],
        )
        self.assertRegex(full.result(), r"^[0-9a-f]{20}$")
        self.assertNotEqual(full.result(), shorter.result())

    def _probe(self, *assignments: str, root: Path | None = None) -> tuple[str, str]:
        root = root or Path(self.temp.name)
        completed = subprocess.run(
            [cast(str, self.make), "--no-print-directory", "GAME_NAME=probe",
             f"BUILD_ROOT={root.as_posix()}",
             f"BUILD_DIR={root.as_posix()}", *assignments,
             "--eval", "nkprobe: ; @echo ARG=[$(strip $(ENHANCEMENT_PACKAGE_ARG))] HASH=$(CODEGEN_PROFILE_HASH)",
             "nkprobe"],
            cwd=ROOT, capture_output=True, text=True, check=False,
        )
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        line = next(text for text in completed.stdout.splitlines() if text.startswith("ARG="))
        arg, _, digest = line.partition(" HASH=")
        return arg.removeprefix("ARG="), digest

    def test_the_code_hook_package_reaches_codegen_and_the_profile(self) -> None:
        # Contract section 9.9: without ENHANCEMENT_CODE_HOOK_PACKAGE the codegen arguments are as
        # before; with it codegen gets --code-hook-package and the profile changes; alone it is still
        # passed, so codegen refuses it instead of building without it.
        # The four Make parses overlap, each under a root of its own.
        probes = _concurrently(
            lambda case: self._probe(*case[1], root=_job_root(Path(self.temp.name), case[0])),
            list(enumerate((
                ("ENHANCEMENT_PACKAGE=a.json",),
                ("ENHANCEMENT_PACKAGE=a.json", "ENHANCEMENT_CODE_HOOK_PACKAGE=h.json"),
                ("ENHANCEMENT_PACKAGE=a.json", "ENHANCEMENT_CODE_HOOK_PACKAGE="),
                ("ENHANCEMENT_CODE_HOOK_PACKAGE=h.json",),
            ))),
        )
        alone, both, emptied, hook_only = (probe.result() for probe in probes)
        alone_arg, alone_hash = alone
        self.assertEqual(alone_arg, "[--enhancement-package=a.json]")
        both_arg, both_hash = both
        self.assertEqual(both_arg, "[--enhancement-package=a.json --code-hook-package=h.json]")
        self.assertNotEqual(alone_hash, both_hash)
        self.assertEqual(emptied[1], alone_hash)
        self.assertEqual(hook_only[0], "[--code-hook-package=h.json]")

    def test_editing_a_package_in_place_regenerates_the_translation(self) -> None:
        # The codegen profile records only the packages' paths, so the codegen rule itself must
        # depend on the package, the code-hook package and the package's .symbols.json sidecar:
        # otherwise an edit at the same path leaves <game>_recomp.c up to date and the binary
        # keeps the old package's translation. The rule's prerequisites are read from make's
        # own database (-p), with nothing built.
        temp = Path(self.temp.name)
        package = temp / "pkg.json"
        package.write_text("{}\n", encoding="utf-8")
        (temp / "pkg.symbols.json").write_text("{}\n", encoding="utf-8")
        hook = temp / "hook.json"
        hook.write_text("{}\n", encoding="utf-8")
        completed = subprocess.run(
            [cast(str, self.make), "-n", "-p", "--no-print-directory", "GAME_NAME=probe",
             f"BUILD_ROOT={temp.as_posix()}", f"BUILD_DIR={temp.as_posix()}",
             f"ENHANCEMENT_PACKAGE={package}", f"ENHANCEMENT_CODE_HOOK_PACKAGE={hook}",
             "--eval", "nkprobe: ;", "nkprobe"],
            cwd=ROOT, capture_output=True, text=True, check=False,
        )
        self.assertEqual(completed.returncode, 0, completed.stderr[-2000:])
        rule = f"{temp.as_posix()}/probe_recomp.c: "
        line = next((text for text in completed.stdout.splitlines() if text.startswith(rule)), "")
        self.assertTrue(line, "make's database has no codegen rule for the probe title")
        prerequisites = line.removeprefix(rule).split()
        for path in (package, temp / "pkg.symbols.json", hook):
            with self.subTest(prerequisite=path.name):
                self.assertIn(path.as_posix(), prerequisites)

    def test_nan_trap_reaches_codegen_when_codegen_args_come_from_the_command_line(self) -> None:
        # NAN_TRAP=1 turns on both halves at once. The gates that run a sub-make with
        # CODEGEN_USER_ARGS on its command line (production-smoke-gap, the platform
        # ladder, the cosim lanes, form-sweep) still get --nan-trap, or the runtime
        # traps would be compiled in while codegen emits no check.
        completed = subprocess.run(
            [cast(str, self.make), "--no-print-directory", "GAME_NAME=probe",
             f"BUILD_ROOT={Path(self.temp.name).as_posix()}",
             f"BUILD_DIR={Path(self.temp.name).as_posix()}",
             "NAN_TRAP=1", "CODEGEN_USER_ARGS=--omit-aot=0x1",
             "--eval", "nkprobe: ; @echo ARGS=[$(strip $(CODEGEN_USER_ARGS))] CFLAGS=[$(filter -DSR_NAN_TRAP,$(CFLAGS))]",
             "nkprobe"],
            cwd=ROOT, capture_output=True, text=True, check=False,
        )
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        line = next(text for text in completed.stdout.splitlines() if text.startswith("ARGS="))
        self.assertEqual(line, "ARGS=[--omit-aot=0x1 --nan-trap] CFLAGS=[-DSR_NAN_TRAP]")

    def test_the_transport_keeps_the_argv_hash(self) -> None:
        # The environment form must hash exactly as the former --entry form did, so
        # existing builds keep their codegen profile. The former form is evaluated in
        # the same Make environment (same compiler resolution) for the comparison.
        former = (
            '$(shell "$(PYTHON)" $(BUILD_PROFILE_TOOL) hash --compiler "$(PYTHON)" '
            '--entry "GAME_NAME=$(GAME_NAME)" --entry "GAME_BASE=$(GAME_BASE)" '
            '--entry "CODEGEN_PROFILE_ARG=$(CODEGEN_PROFILE_ARG)" '
            '--entry "EXTRA_ELF_ARGS=$(EXTRA_ELF_ARGS)" --entry "EXTRA_SPAN_ARG=$(EXTRA_SPAN_ARG)" '
            '--entry "FUNCS_PER_CHUNK=$(FUNCS_PER_CHUNK)" '
            '--entry "CODEGEN_USER_ARGS=$(CODEGEN_USER_ARGS)" '
            '--entry "CODEGEN_TOOL=$(CODEGEN_TOOL)" --file "$(CPU_STATE_ABI_HEADER)" '
            '--entry "CHUNK_TARGET_BYTES=$(CHUNK_TARGET_BYTES)")'
        )
        completed = subprocess.run(
            [cast(str, self.make), "--no-print-directory", "GAME_NAME=probe",
             f"BUILD_ROOT={Path(self.temp.name).as_posix()}",
            f"BUILD_DIR={Path(self.temp.name).as_posix()}",
             "GAME_EXTRA_ELFS=tests/fixtures/a.prx@runtime tests/fixtures/b.prx@0x08900000",
             "CHUNK_TARGET_BYTES=65536",
             "--eval", f"nkprobe: ; @echo NEW=$(CODEGEN_PROFILE_HASH) OLD={former}",
             "nkprobe"],
            cwd=ROOT, capture_output=True, text=True, check=False,
        )
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        line = next(text for text in completed.stdout.splitlines() if text.startswith("NEW="))
        new_hash, _, old_part = line.partition(" OLD=")
        self.assertRegex(old_part, r"^[0-9a-f]{20}$")
        self.assertEqual(new_hash.removeprefix("NEW="), old_part)


class GuestInputTransportTests(unittest.TestCase):
    """The guest-input pathname boundary: no shell interpretation, no lost freshness.

    Every test here drives the REAL repository Makefile. A mutation test that
    builds its own toy Makefile only proves a property of cmd.exe and would keep
    passing after the hardening was reverted, so each mutation below edits a copy
    of the real Makefile and asserts the real one behaves differently.
    """

    # A legal Windows filename containing `&`, which is a command separator to
    # cmd.exe and a background operator to a POSIX shell. Either way, a recipe
    # that interpolates it raw hands `ver` to a command interpreter.
    SPLIT_NAME = "split&ver&tail.elf"
    VER_OUTPUT = "Microsoft Windows [Version"

    # WHICH shell GNU Make dispatches to is a property of the host, not of the
    # defect: Make prefers a POSIX `sh` when one is on PATH (it is, under MSYS2)
    # and falls back to cmd.exe otherwise. So the evidence that pathname data
    # reached an interpreter has more than one shape, and pinning only cmd.exe's
    # made this suite host-dependent in both directions:
    #
    #   * the M1 mutation could not reproduce the pre-fix behavior at all, because
    #     `ver` is a cmd builtin that `sh` does not have -- the regression was
    #     permanently red on an MSYS2 host, which is how a real gate rots into
    #     noise;
    #   * worse, the POSITIVE test only rejected cmd.exe's signatures, so an
    #     injection dispatched through `sh` would have satisfied it.
    #
    # Assert the property -- "a fragment of the pathname was dispatched as a
    # command" -- rather than one host's spelling of it.
    INJECTION_SIGNATURES = (
        VER_OUTPUT,                          # cmd.exe ran `ver`
        "is not recognized as an internal",  # cmd.exe tried to resolve a fragment
    )
    # POSIX shells (dash, bash, sh) report an attempted `ver` execution as
    # `ver: not found` or `ver: command not found`. Under `&`, the background `ver`
    # shell and the foreground `tail.elf` one share stderr, and dash writes an
    # error's `/bin/sh: 1: ` prefix, its message and its newline separately, so the
    # two errors interleave at those writes: `ver: not found` can land at column 0,
    # right after the other shell's `not found` with no newline between, or before
    # the other shell's prefix on its own line. Requiring line start, `:`,
    # horizontal whitespace or another error's `not found` before `ver:` rejects
    # lookalikes such as `server: not found` and echoed path fragments such as
    # `split&ver: not found`; what follows it may be the other shell's output.
    POSIX_VER_NOT_FOUND_RE = re.compile(
        r"(?:^|[: \t]|not found)(ver: (?:command )?not found)",
        re.MULTILINE,
    )

    def test_injection_signatures_cover_each_shell_make_dispatches_to(self) -> None:
        """Each interpreter's spelling of "ran a pathname fragment" is recognized."""
        for message in ("Microsoft Windows [Version 10.0.26100.1]",
                        "'tail.elf' is not recognized as an internal or external command,",
                        "/bin/sh: line 1: ver: command not found",
                        "/bin/sh: 1: ver: not found"):
            with self.subTest(message=message):
                self.assertTrue(self._injection_evidence(f"prxload: ok\n{message}\n"))
        self.assertEqual(self._injection_evidence("image written: test_gi_split_image.bin\n"), [])

    def test_injection_evidence_handles_interleaved_shell_output(self) -> None:
        """Interleaved shell stderr still proves `ver` ran; echoed paths and lookalikes do not."""
        positives = (
            ("interleaved_dash", "/bin/sh: 1: /bin/sh: 1: tail.elf: not found\nver: not found\n"),
            ("interleaved_bash", "bash: line 1: bash: line 1: tail.elf: command not found\nver: command not found\n"),
            # The other shell's newline written after `ver`'s message, as a loaded
            # host produced on 2026-12-02 (dash 0.5.12).
            ("glued_after_dash", "/bin/sh: 1: /bin/sh: 1: tail.elf: not foundver: not found\n"),
            ("glued_after_bash",
             "bash: line 1: bash: line 1: tail.elf: command not foundver: command not found\n"),
            ("glued_before_dash", "/bin/sh: 1: /bin/sh: 1: ver: not foundtail.elf: not found\n\n"),
            ("prefix_after_dash", "/bin/sh: 1: ver: not found/bin/sh: 1: \ntail.elf: not found\n"),
            ("normal_dash", "/bin/sh: 1: ver: not found\n"),
            ("bash_command_not_found", "bash: line 1: ver: command not found\n"),
            ("windows_ver_output", "Microsoft Windows [Version 10.0.26100.1]\n"),
            ("windows_not_recognized", "'tail.elf' is not recognized as an internal or external command,\n"),
        )
        for label, sample in positives:
            with self.subTest(kind="positive", case=label):
                self.assertTrue(
                    self._injection_evidence(sample),
                    f"expected injection evidence for {label!r} in:\n{sample}",
                )

        negatives = (
            ("no_ver_execution", "image written: test_gi_split_image.bin\n"),
            ("empty_output", ""),
            ("echoed_quoted_path", '"python" tools/prxload.py "build/test_gi_split/split&ver&tail.elf" 0x08804000\n'),
            ("tail_elf_not_found_alone", "/bin/sh: 1: tail.elf: not found\n"),
            ("tail_elf_bare_not_found", "tail.elf: not found\n"),
            ("word_ending_in_ver_dash", "/bin/sh: 1: server: not found\n"),
            ("word_ending_in_ver_bare", "server: not found\n"),
            ("word_ending_in_ver_bash", "bash: line 1: server: command not found\n"),
            ("amp_attached_ver_not_found", "split&ver: not found\n"),
            ("path_attached_ver_not_found", "build/dir/ver: not found\n"),
            ("word_ending_in_ver_after_not_found", "/bin/sh: 1: tail.elf: not foundserver: not found\n"),
            ("amp_attached_after_not_found", "/bin/sh: 1: tail.elf: not foundsplit&ver: not found\n"),
        )
        for label, sample in negatives:
            with self.subTest(kind="negative", case=label):
                self.assertEqual(
                    self._injection_evidence(sample), [],
                    f"unexpected injection evidence for {label!r} in:\n{sample}",
                )

    def _injection_evidence(self, blob: str) -> list[str]:
        hits = [marker for marker in self.INJECTION_SIGNATURES if marker in blob]
        match = self.POSIX_VER_NOT_FOUND_RE.search(blob)
        if match is not None:
            hits.append(match.group(1))
        return hits

    def setUp(self) -> None:
        self.make = shutil.which("mingw32-make") or shutil.which("make")
        if not self.make:
            self.skipTest("GNU Make is required")
        self.root = _make_safe_temp_dir("nakagawa-guest-input-")
        self.addCleanup(shutil.rmtree, self.root, True)
        # The scratch BUILD_ROOT every build here lands under. Nothing is written to
        # the checkout's own build/, so a developer's title builds are never touched.
        self.build_root = self.root / "build"

    # -- helpers ---------------------------------------------------------

    @staticmethod
    def _write_minimal_elf(path: Path) -> None:
        path.parent.mkdir(parents=True, exist_ok=True)
        payload_off = 52 + 32
        filesz = 8
        blob = bytearray(payload_off + filesz)
        blob[:8] = b"\x7fELF\x01\x01\x01\x00"
        struct.pack_into(
            "<HHIIIIIHHHHHH", blob, 16,
            2, 8, 1, 0x08804000, 52, 0, 0, 52, 32, 1, 0, 0, 0,
        )
        struct.pack_into(
            "<8I", blob, 52,
            1, payload_off, 0x08804000, 0x08804000, filesz, filesz, 5, 4,
        )
        struct.pack_into("<2I", blob, payload_off, 0x03E00008, 0x00000000)
        path.write_bytes(blob)

    def _build_dir(self, name: str, build_root: Path | None = None) -> Path:
        return (build_root or self.build_root) / name

    def _make(self, game_name: str, elf: str, *, makefile: Path | None = None,
              target: str | None = None, extra: tuple[str, ...] = (),
              build_root: Path | None = None) -> subprocess.CompletedProcess:
        root = build_root or self.build_root
        tgt = target or f"{self._build_dir(game_name, root).as_posix()}/{game_name}_image.bin"
        cmd = [cast(str, self.make), "--no-print-directory"]
        if makefile is not None:
            cmd += ["-f", str(makefile)]
        cmd += [tgt, f"BUILD_ROOT={root.as_posix()}", f"GAME_NAME={game_name}",
                f"GAME_ELF={elf}", "GAME_BASE=0x08804000", "GAME_ENTRY=0x08804000", *extra]
        return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True,
                              encoding="utf-8", errors="replace", check=False)

    @staticmethod
    def _blob(proc: subprocess.CompletedProcess) -> str:
        return (proc.stdout or "") + (proc.stderr or "")

    def _mutate_makefile(self, *replacements: tuple[str, str]) -> Path:
        """Return a copy of the real Makefile with `replacements` applied.

        Each replacement must actually match, so the mutation cannot silently
        become a no-op if the Makefile is refactored.
        """
        text = read_makefile(ROOT)
        for old, new in replacements:
            self.assertIn(old, text, f"mutation anchor vanished from Makefile: {old!r}")
            text = text.replace(old, new, 1)
        mutant = self.root / "Makefile.mutant"
        mutant.write_text(text, encoding="utf-8", newline="\n")
        return mutant

    # -- B: no shell interpretation --------------------------------------

    def test_metacharacter_pathname_reaches_no_command_interpreter(self) -> None:
        """A legal pathname containing `&` must not be dispatched as a command."""
        build = self._build_dir("test_gi_split")
        elf = build / self.SPLIT_NAME
        self._write_minimal_elf(elf)

        proc = self._make("test_gi_split", elf.as_posix())
        blob = self._blob(proc)
        self.assertEqual(
            self._injection_evidence(blob), [],
            "a command interpreter saw a fragment of the pathname:\n" + blob)
        self.assertEqual(proc.returncode, 0, blob)
        self.assertTrue((build / "test_gi_split_image.bin").is_file(), blob)

    def test_M1_mutation_raw_recipe_interpolation_reintroduces_command_execution(self) -> None:
        """M1: restoring raw $(GAME_ELF) in the recipe must make the above test fail.

        It runs on every host: `&` splits the command for cmd.exe and backgrounds it for a
        POSIX shell, so each host proves the signature list matches its own shell.
        """
        elf = self._build_dir("test_gi_m1") / self.SPLIT_NAME
        self._write_minimal_elf(elf)

        mutant = self._mutate_makefile(
            ("$(BUILD_DIR)/$(GAME_NAME)_image.bin: $(GAME_INPUT_PREREQ) tools/prxload.py\n"
             "\t\"$(PYTHON)\" tools/prxload.py --env-elf $(GAME_BASE)",
             "$(BUILD_DIR)/$(GAME_NAME)_image.bin: tools/prxload.py\n"
             "\t\"$(PYTHON)\" tools/prxload.py $(GAME_ELF) $(GAME_BASE)"),
        )
        blob = self._blob(self._make("test_gi_m1", elf.as_posix(), makefile=mutant))
        self.assertTrue(
            self._injection_evidence(blob),
            "mutation did not reproduce the pre-fix command execution; this "
            "regression is no longer load-bearing. Expected one of "
            f"{self.INJECTION_SIGNATURES} or regex "
            f"{self.POSIX_VER_NOT_FOUND_RE.pattern!r} in:\n" + blob)

    def test_M1b_sibling_inputs_are_transported_too(self) -> None:
        """GAME_PSP_HEADER shares the recipe, and so must share the transport."""
        build = self._build_dir("test_gi_hdr")
        elf = build / "plain.elf"
        self._write_minimal_elf(elf)
        hdr = build / "hdr&ver&tail.BIN"
        hdr.write_bytes(b"\x00" * 64)

        proc = self._make("test_gi_hdr", elf.as_posix(),
                          extra=(f"GAME_PSP_HEADER={hdr.as_posix()}",))
        blob = self._blob(proc)
        self.assertEqual(
            self._injection_evidence(blob), [],
            "GAME_PSP_HEADER still reaches a command interpreter:\n" + blob)

    # -- D: freshness is preserved, not dropped --------------------------

    def _first_build(self, game: str, elf: Path, build_root: Path | None = None) -> Path:
        self._write_minimal_elf(elf)
        proc = self._make(game, elf.as_posix(), build_root=build_root)
        self.assertEqual(proc.returncode, 0, self._blob(proc))
        return elf

    def test_changing_the_elf_rebuilds_for_every_pathname_shape(self) -> None:
        """D: the dependency edge must survive names Make cannot put in a prereq list."""
        shapes = {
            "plain": "plain.elf",
            "space": "my test game.elf",
            "parens": "Game (USA) (v1.0).elf",
            "amp": "Rock & Roll.elf",
            "caret": "game^caret.elf",
            "bracket": "br[ack]ets.elf",
            "semi": "semi;colon.elf",
            "equals": "eq=uals.elf",
            "quote": "sin'gle.elf",
            "dash": "-leading-dash.elf",
            "pct": "pct%PATH%.elf",
        }
        def check_shape(key: str, base: str) -> None:
            # Each shape builds twice under a BUILD_ROOT of its own, so the shapes overlap.
            game = f"test_gi_d_{key}"
            root = _job_root(self.root, key)
            build = self._build_dir(game, root)
            elf = self._first_build(game, build / base, root)
            image = build / f"{game}_image.bin"
            self.assertTrue(image.is_file())

            before = image.stat().st_mtime_ns
            # The input stamp is rewritten by Make, so also make the
            # existing output unambiguously old.  This avoids relying on
            # Windows' one-second timestamp resolution for the stamp and
            # keeps the assertion about the dependency edge deterministic.
            _set_mtime_before(image)
            _set_mtime_after(elf, image)
            proc = self._make(game, elf.as_posix(), build_root=root)
            self.assertEqual(proc.returncode, 0, self._blob(proc))
            self.assertGreater(
                image.stat().st_mtime_ns, before,
                f"changing the ELF did not rebuild for shape {key!r}: the dependency "
                f"edge was dropped and a stale image would be reused",
            )

        checks = _concurrently(lambda shape: check_shape(*shape), list(shapes.items()))
        for key, check in zip(shapes, checks, strict=True):
            with self.subTest(shape=key):
                check.result()

    def test_M2_mutation_dropping_the_stamp_edge_loses_freshness(self) -> None:
        """M2: removing the stamp prerequisite must make the freshness test fail."""
        game = "test_gi_m2"
        build = self._build_dir(game)
        elf = build / "plain.elf"
        mutant = self._mutate_makefile(
            ("$(BUILD_DIR)/$(GAME_NAME)_image.bin: $(GAME_INPUT_PREREQ) tools/prxload.py",
             "$(BUILD_DIR)/$(GAME_NAME)_image.bin: tools/prxload.py"),
        )
        self._write_minimal_elf(elf)
        proc = self._make(game, elf.as_posix(), makefile=mutant)
        self.assertEqual(proc.returncode, 0, self._blob(proc))
        image = build / f"{game}_image.bin"
        before = image.stat().st_mtime_ns

        _set_mtime_after(elf, image)
        self._make(game, elf.as_posix(), makefile=mutant)
        self.assertEqual(
            image.stat().st_mtime_ns, before,
            "mutation did not drop the dependency edge; the freshness regression "
            "is no longer load-bearing",
        )

    # -- E: an absent input fails, it does not reuse stale output ---------

    def test_M4_deleting_the_elf_fails_instead_of_reusing_stale_output(self) -> None:
        """E: an up-to-date target must not mask a missing input.

        GNU Make only reports a missing prerequisite when it decides to remake,
        so a target that looks up to date silently survives its input being
        deleted. The stamp is FORCE-checked, so the absence is caught.
        """
        game = "test_gi_e"
        build = self._build_dir(game)
        elf = self._first_build(game, build / "plain.elf")
        image = build / f"{game}_image.bin"
        self.assertTrue(image.is_file())

        # Confirm the target really is considered up to date before deleting.
        proc = self._make(game, elf.as_posix())
        self.assertEqual(proc.returncode, 0, self._blob(proc))

        elf.unlink()
        proc = self._make(game, elf.as_posix())
        self.assertNotEqual(
            proc.returncode, 0,
            "build succeeded with its guest input deleted, reusing stale output:\n"
            + self._blob(proc),
        )
        self.assertIn("GAME_ELF does not exist", self._blob(proc))
        self.assertTrue(image.is_file(), "the stale image should be left in place, not deleted")

    def test_invalid_values_fail_closed(self) -> None:
        """Empty, whitespace-only, and directory values must not build."""
        game = "test_gi_invalid"
        build = self._build_dir(game)
        self._first_build(game, build / "plain.elf")

        cases = (
            ("empty", "", "empty or whitespace-only"),
            ("whitespace", "   ", "empty or whitespace-only"),
            ("missing", (self.build_root / "does" / "not" / "exist.elf").as_posix(), "does not exist"),
            ("directory", build.as_posix(), "is a directory"),
        )
        # Each refusal runs under a BUILD_ROOT of its own, so the four overlap without sharing
        # anything a parse writes.
        runs = _concurrently(
            lambda case: self._make(game, case[1], build_root=_job_root(self.root, case[0])),
            cases,
        )
        for (label, _value, expect), run in zip(cases, runs, strict=True):
            with self.subTest(value=label):
                proc = run.result()
                self.assertNotEqual(proc.returncode, 0,
                                    f"{label} GAME_ELF was accepted:\n" + self._blob(proc))
                self.assertIn(expect, self._blob(proc))

    def test_public_lane_without_a_declared_guest_input_is_not_forced_to_invent_one(self) -> None:
        """A caller that supplies its own generated artifacts needs no GAME_ELF.

        The synthetic VFPU fuzz lane (.github/workflows/ci.yml) hand-writes
        <game>_recomp.c and never names a guest ELF. Making the guest-input stamp
        an unconditional prerequisite broke that lane, because a FORCE-checked
        stamp demanded an ELF nothing was going to read.
        """
        game = "test_gi_public"
        build = self._build_dir(game)
        build.mkdir(parents=True, exist_ok=True)
        base = [cast(str, self.make), "--no-print-directory", f"GAME_NAME={game}",
                f"BUILD_ROOT={self.build_root.as_posix()}", f"BUILD_DIR={build.as_posix()}"]

        # Settle the profile stamps first. CI creates them in earlier steps, so by the
        # time it hand-writes <game>_recomp.c that file is the newest prerequisite and
        # the codegen recipe is not triggered at all. Writing recomp.c against a fresh
        # build directory instead makes the just-created profile stamp newer, which
        # triggers codegen and fails on main too -- a different, pre-existing condition
        # that would mask what this test is actually pinning.
        subprocess.run(base + ["compiler-info"], cwd=ROOT, capture_output=True,
                       text=True, check=False)
        (build / f"{game}_recomp.c").write_text("void f_00304290(void *s) { (void)s; }\n",
                                                encoding="ascii")
        (build / f"{game}_recomp_funcs.h").write_text("", encoding="ascii")
        generated_inputs = tuple(p for p in build.iterdir() if p.is_file())
        _set_mtime_after(build / f"{game}_recomp.c", *generated_inputs)
        _set_mtime_after(build / f"{game}_recomp_funcs.h", build / f"{game}_recomp.c")

        proc = subprocess.run(base + [f"{build.as_posix()}/{game}_recomp.c"], cwd=ROOT,
                              capture_output=True, text=True,
                              encoding="utf-8", errors="replace", check=False)
        blob = (proc.stdout or "") + (proc.stderr or "")
        self.assertEqual(proc.returncode, 0,
                         "a lane that declares no GAME_ELF was forced to supply one:\n" + blob)
        self.assertNotIn("GAME_ELF does not exist", blob, blob)

    def test_the_makefile_default_guest_elf_does_not_reach_recipe_environments(self) -> None:
        """The `?=` default must never masquerade as an operator-declared input.

        An unconditional `export GAME_ELF` put eboot.elf into every recipe's
        environment, so a make nested inside any repository recipe -- the suite
        under `make test` or `make contrib-check` -- saw origin GAME_ELF =
        environment, which GAME_INPUT_TRACKED reads as "the operator declared
        an input": the guest-input stamp was demanded for a lane that declares
        none. That is exactly how the public-lane test above failed whenever
        the suite ran through make, and why the same suite passed when run
        directly. A default without a file behind it must stay invisible to
        recipes; a declared value (command line, operator environment) still
        reaches them, and a default that exists on disk is exported by design.
        """
        if (ROOT / "eboot.elf").exists():
            self.skipTest("the fixed default exists on disk and is exported by design")
        probe = ('--eval=probe-guest-env: ; @"$(PYTHON)" -c '
                 "\"import os; print('GAME_ELF_IN_ENV=' + str(os.environ.get('GAME_ELF')))\"")
        proc = subprocess.run(
            [cast(str, self.make), "--no-print-directory", f"BUILD_ROOT={self.build_root.as_posix()}",
             probe, "probe-guest-env"],
            cwd=ROOT, capture_output=True, text=True,
            encoding="utf-8", errors="replace", check=False)
        blob = self._blob(proc)
        if proc.returncode != 0 and "unrecognized option" in blob:
            self.skipTest("this GNU Make has no --eval support")
        self.assertEqual(proc.returncode, 0, blob)
        lines = [ln for ln in (proc.stdout or "").splitlines()
                 if ln.startswith("GAME_ELF_IN_ENV=")]
        self.assertEqual(len(lines), 1, "the environment probe did not run:\n" + blob)
        ambient = os.environ.get("GAME_ELF")
        if ambient is None:
            self.assertEqual(
                lines[0], "GAME_ELF_IN_ENV=None",
                "the Makefile's default GAME_ELF leaked into a recipe environment:\n" + blob)
        else:
            self.assertEqual(
                lines[0], "GAME_ELF_IN_ENV=" + ambient,
                "an ambient GAME_ELF was not passed through unchanged:\n" + blob)

    # -- Make is also a parser -------------------------------------------

    def test_M5_make_expands_dollar_in_the_value_and_the_build_fails_closed(self) -> None:
        """M5: `$` is consumed by GNU Make upstream of any transport.

        This is a real, measured parser case, not a hypothetical: the value is
        corrupted before the environment is written, so the only correct
        behaviour is to fail on the corrupted name rather than open a different
        file. `$$` is the working escape.
        """
        game = "test_gi_m5"
        build = self._build_dir(game)
        elf = build / "dol$lar.elf"
        self._write_minimal_elf(elf)

        proc = self._make(game, elf.as_posix())
        blob = self._blob(proc)
        self.assertNotEqual(proc.returncode, 0, "Make no longer eats `$`; re-derive this case")
        self.assertIn(f"does not exist: {build.as_posix()}/dolar.elf", blob,
                      "Make's `$` expansion changed shape:\n" + blob)

        escaped = self._make(game, elf.as_posix().replace("$", "$$"))
        self.assertEqual(escaped.returncode, 0,
                         "the documented `$$` escape no longer works:\n" + self._blob(escaped))
        self.assertTrue((build / f"{game}_image.bin").is_file())


class GuestInputSourcePrecedenceTests(unittest.TestCase):
    """M3: two disagreeing sources for one input must fail, never be reconciled."""

    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory(prefix="nakagawa-guest-src-")
        self.root = Path(self.temp.name)
        self.elf = self.root / "real.elf"
        GuestInputTransportTests._write_minimal_elf(self.elf)
        self.decoy = self.root / "decoy.elf"
        GuestInputTransportTests._write_minimal_elf(self.decoy)

    def tearDown(self) -> None:
        self.temp.cleanup()

    def _run(self, tool: str, *args: str) -> subprocess.CompletedProcess:
        env = {**os.environ, "GAME_ELF": str(self.elf)}
        return subprocess.run([sys.executable, str(ROOT / "tools" / tool), *args],
                              cwd=ROOT, env=env, capture_output=True, text=True,
                              encoding="utf-8", errors="replace", check=False)

    def test_env_and_positional_disagreeing_is_refused(self) -> None:
        cases = {
            "prxload.py": ("--env-elf", str(self.decoy), "0x08804000"),
            "codegen.py": ("--env-elf", str(self.decoy), str(self.root / "out.c"),
                           "--base=0x08804000", "--profile=none"),
            "imports.py": ("--env-elf", str(self.decoy), "0x08804000"),
            "vfpu_fuzz_gen.py": ("--env-elf", str(self.decoy), str(self.root / "out.h"),
                                 "--base=0x08804000"),
        }
        for tool, args in cases.items():
            with self.subTest(tool=tool):
                before = self.decoy.read_bytes()
                proc = self._run(tool, *args)
                self.assertNotEqual(proc.returncode, 0,
                                    f"{tool} silently reconciled two sources:\n"
                                    + proc.stdout + proc.stderr)
                self.assertEqual(
                    self.decoy.read_bytes(), before,
                    f"{tool} OVERWROTE the extra positional -- a guest ELF passed alongside "
                    f"--env-elf would be destroyed",
                )

    def test_verify_gates_refuses_two_sources(self) -> None:
        proc = self._run("verify_gates.py", "--cc", "gcc", "--elf", str(self.decoy),
                         "--env-elf", "--run-elf", "x", "--workdir", str(self.root))
        self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("conflicting sources", proc.stdout + proc.stderr)

    def test_legacy_positional_form_still_works(self) -> None:
        """The env form is additive: the documented positional call must not regress."""
        out = self.root / "legacy_image.bin"
        proc = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "prxload.py"), str(self.elf),
             "0x08804000", f"--out={out}"],
            cwd=ROOT, capture_output=True, text=True, check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertTrue(out.is_file())

    def test_pathname_containing_equals_is_not_a_verification_spec(self) -> None:
        """A legal `name=value.elf` pathname must not be parsed as `pc=word`."""
        weird = self.root / "eq=uals.elf"
        GuestInputTransportTests._write_minimal_elf(weird)
        out = self.root / "eq_image.bin"
        proc = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "prxload.py"), str(weird),
             "0x08804000", f"--out={out}"],
            cwd=ROOT, capture_output=True, text=True, check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertTrue(out.is_file())


class ShellPortabilityAndRecipeTruthTests(unittest.TestCase):
    """Regression and structural tests for Windows cmd.exe / MSYS2 / POSIX shell recipe truth.

    Make executes recipes using the active shell (cmd.exe on Windows when sh is
    absent, or sh under MSYS2/Linux). Recipes must not introduce accidental shell
    assumptions:
      - cmd.exe treats tab-indented `#` as an executable name ('#' is not recognized).
      - cmd.exe has no `true` built-in, so `&& true` fails with exit code 1.
      - Unix `rm -f` fails under cmd.exe; Python Path.unlink is portable.
      - Posix `test -f` fails under cmd.exe; cmd `if not exist` fails under sh.
    """

    def setUp(self) -> None:
        self.makefile_text = read_makefile(ROOT)
        self.make = shutil.which("mingw32-make") or shutil.which("make")

    def test_makefile_has_no_tab_indented_comments_in_recipes(self) -> None:
        """Physical lines starting with tab must not start with '#'.

        Under Windows cmd.exe, Make passes '# comment' directly to cmd.exe which fails:
        '#' is not recognized as an internal or external command, operable program or batch file.
        Comments belong outside recipes or as un-indented lines.
        """
        offenders = []
        for line_no, line in enumerate(self.makefile_text.splitlines(), start=1):
            if line.startswith("\t#") or line.startswith("\t #"):
                offenders.append(f"Makefile:{line_no}: {line.strip()}")
        self.assertEqual(
            offenders, [],
            "Makefile contains tab-indented comments in recipes which break Windows cmd.exe:\n"
            + "\n".join(offenders),
        )

    def test_makefile_recipes_do_not_use_unix_true_or_chained_and_true(self) -> None:
        """Recipes must not chain with `&& true` or invoke `true` directly.

        `true` does not exist in standard Windows cmd.exe. Make recipes should use
        newline-separated execution or explicit target dependencies.
        """
        offenders = []
        for line_no, line in enumerate(self.makefile_text.splitlines(), start=1):
            if line.startswith("\t") and re.search(r"\btrue\b", line):
                offenders.append(f"Makefile:{line_no}: {line.strip()}")
        self.assertEqual(
            offenders, [],
            "Makefile recipes contain 'true' which fails under Windows cmd.exe:\n"
            + "\n".join(offenders),
        )

    def test_makefile_recipes_do_not_use_unix_mkdir_p(self) -> None:
        offenders = []
        for line_no, line in enumerate(self.makefile_text.splitlines(), start=1):
            if line.startswith("\t") and re.search(r"\bmkdir\s+-p\b", line):
                offenders.append(f"Makefile:{line_no}: {line.strip()}")
        self.assertEqual(
            offenders, [],
            "Makefile recipes contain 'mkdir -p' which fails under Windows cmd.exe:\n"
            + "\n".join(offenders),
        )

    def test_makefile_recipes_do_not_use_raw_rm(self) -> None:
        """Recipes must not rely on Unix `rm` for cleanup when Python is available."""
        offenders = []
        for line_no, line in enumerate(self.makefile_text.splitlines(), start=1):
            if line.startswith("\t") and re.search(r"\brm\s+-[rf]", line):
                offenders.append(f"Makefile:{line_no}: {line.strip()}")
        self.assertEqual(
            offenders, [],
            "Makefile recipes contain 'rm -f' which is not portable to Windows cmd.exe:\n"
            + "\n".join(offenders),
        )

    def test_makefile_recipes_do_not_use_shell_conditionals(self) -> None:
        """Recipes must not use shell-specific test -f or cmd if not exist."""
        offenders = []
        for line_no, line in enumerate(self.makefile_text.splitlines(), start=1):
            if line.startswith("\t") and (re.search(r"\btest\s+-[fdsew]", line) or "if not exist" in line):
                offenders.append(f"Makefile:{line_no}: {line.strip()}")
        self.assertEqual(
            offenders, [],
            "Makefile recipes contain shell-specific conditional commands:\n"
            + "\n".join(offenders),
        )

    def test_matrix_recipes_fail_fast_on_first_configuration_failure(self) -> None:
        """Mutation test: verify that a failing sub-configuration causes the aggregate target to fail.

        When Make runs newline-separated recipe lines, any non-zero exit code must immediately
        abort the target with non-zero exit status (fail-closed behavior preserved). The
        bad manifest is the first configuration's (generic); each configuration generates
        its title header under title-config/<cfg>/ before it compiles anything, so the
        failure must name the manifest, and no later configuration may have started.
        """
        if not self.make:
            self.skipTest("GNU Make is required")

        targets = (
            ("sched-selftest", "SCHED_SELFTEST_MANIFEST_generic"),
            ("dispatch-isolation-selftest", "DISPATCH_ISO_MANIFEST_generic"),
        )
        # Each target runs under a scratch BUILD_ROOT of its own, so the two matrices overlap.
        roots = {target: _scratch_build_root(self, "matrix") for target, _ in targets}
        runs = _concurrently(
            lambda case: subprocess.run(
                [
                    cast(str, self.make),
                    "--no-print-directory",
                    case[0],
                    f"{case[1]}=nonexistent_manifest_fixture.json",
                    f"BUILD_ROOT={roots[case[0]].as_posix()}",
                ],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=False,
            ),
            targets,
        )
        for (target, _override_var), run in zip(targets, runs, strict=True):
            with self.subTest(target=target):
                proc = run.result()
                blob = proc.stdout + proc.stderr
                self.assertNotEqual(
                    proc.returncode, 0,
                    f"{target} did not fail when a configuration was invalid:\n" + blob,
                )
                # Any Make failure (no compiler, no SDL3, a broken source) would satisfy the
                # exit status alone; the failure must be the manifest's.
                self.assertIn("nonexistent_manifest_fixture.json: manifest is not a regular file",
                              blob, f"{target} failed, but not on the bad manifest:\n{blob}")
                self.assertIn("title-config/generic/", blob, blob)
                for later in ("fixture-a", "fixture-b"):
                    self.assertNotIn(f"title-config/{later}/", blob,
                                     f"{target} ran the {later} configuration after generic failed:\n{blob}")


#: The guard a recipe written for a POSIX sh names on its first line (Makefile, "RECIPE SHELL").
POSIX_SHELL_GUARD = "$(NK_REQUIRE_POSIX_SHELL)"

_SHELL_STRING = re.compile(r'"(?:\\.|[^"\\])*"|\'[^\']*\'')
_SHELL_ANYWHERE = {
    "command substitution": re.compile(r"\$\$\(|`"),
    "shell variable": re.compile(r"\$\$(?:\{|[A-Za-z_?#!*0-9])"),
    "/dev/ device": re.compile(r"/dev/(?:null|stdin|stdout|stderr|tty)\b"),
}
#: Words that, in command position, mean sh syntax or a POSIX utility cmd.exe does not have.
#: A bare `:` is absent on purpose: mingw32-make runs it as a no-op under cmd.exe too.
_POSIX_COMMAND_WORDS = frozenset({
    "if", "then", "else", "elif", "fi", "for", "while", "until", "do", "done", "case", "esac",
    "[", "test", "{", "}", "export", "set", "unset", "trap", "exec", "true", "false",
    "rm", "cp", "mv", "cat", "grep", "sed", "awk", "touch", "ls", "find", "xargs", "head",
    "tail", "wc", "tee", "printf", "sh", "bash", "env", "cmp", "diff", "mkdir", "chmod",
    "sort", "uniq", "tr", "cut",
})
_SHELL_ASSIGNMENT = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*=")
_DATABASE_RECIPE = re.compile(r"^#  recipe to execute \(from '([^']+)', line (\d+)\):$")
_DATABASE_MACRO = re.compile(r"^define (\S+)\n(.*?)\nendef$", re.S | re.M)
_MACRO_REFERENCE = re.compile(r"\$\((?:call\s+)?([A-Za-z_][A-Za-z0-9_]*)")


def _database_macros(database: str) -> dict[str, str]:
    """Every multi-line ``define`` in ``make -p`` output: name -> its unexpanded body."""
    return {match.group(1): match.group(2) for match in _DATABASE_MACRO.finditer(database)}


def _macro_commands(text: str, macros: dict[str, str], seen: frozenset[str] = frozenset()
                    ) -> list[tuple[str, str]]:
    """(macro name, command) for each line of every macro ``text`` names, nested ones too.

    A recipe such as ``$(call NC_COMPILE_OBJECTS,...)`` takes its commands from the macro's
    body, which the recipe text hides behind one Make reference.
    """
    found: list[tuple[str, str]] = []
    for name in _MACRO_REFERENCE.findall(text):
        if name not in macros or name in seen:
            continue
        body = macros[name]
        found.extend((name, command) for command in _recipe_commands(body.splitlines()))
        found.extend(_macro_commands(body, macros, seen | {name}))
    return found


def _without_make_references(text: str, replacement: str = " MREF ") -> str:
    """``text`` with every ``$(...)`` / ``${...}`` Make reference, nested or not, replaced.

    ``$$`` is the recipe's literal dollar for the shell and stays. Parentheses inside a
    reference's text (an $(error ...) message, say) are balanced by the scan, so a
    reference is removed whole. A shell operator that ends a reference's text stays after
    the replacement: `$(foreach s,$(SRCS),cc $(s) &&) true` expands to commands joined by
    `&&`, so the `true` after it is a command, not an argument.
    """
    out: list[str] = []
    index = 0
    while index < len(text):
        if text.startswith("$$", index):
            out.append("$$")
            index += 2
            continue
        if text[index] == "$" and index + 1 < len(text) and text[index + 1] in "({":
            opener = text[index + 1]
            closer = ")" if opener == "(" else "}"
            depth = 0
            end = index + 1
            while end < len(text):
                if text[end] == opener:
                    depth += 1
                elif text[end] == closer:
                    depth -= 1
                    if depth == 0:
                        break
                end += 1
            out.append(replacement)
            trailing = re.search(r"(&&|\|\||[;|])\s*$", text[index + 2:end])
            if trailing:
                out.append(trailing.group(1) + " ")
            index = end + 1
            continue
        out.append(text[index])
        index += 1
    return "".join(out)


def posix_shell_constructs(command: str) -> list[str]:
    """The POSIX-sh-only constructs in one recipe command (continuation lines joined).

    What cmd.exe cannot run the same way: sh keywords and `[`/`test`, a `VAR=value cmd`
    environment prefix, `$$var` and `$$(...)` expansion, `/dev/null`, `;` between
    commands (cmd.exe keeps it as text, so `echo x; exit 2` prints and exits 0), and the
    POSIX utilities a plain Windows PATH lacks. Make references are removed first, so a
    `$(if ...)` or a `VAR=value` argument to `$(MAKE)` is not mistaken for shell syntax;
    quoted strings are removed before the command-position checks, so the `;` and `for`
    inside a `python -c "..."` program do not count either.
    """
    found: set[str] = set()
    for name, pattern in _SHELL_ANYWHERE.items():
        if pattern.search(command.replace("$$$$", "")):
            found.add(name)
    body = _SHELL_STRING.sub(" STR ", _without_make_references(command))
    if ";" in body:
        found.add("';' between commands")
    for part in re.split(r"&&|\|\||[;|&\n()]", body):
        words = part.split()
        if not words:
            continue
        word = words[0].lstrip("@-+!") or (words[1] if len(words) > 1 else "")
        if _SHELL_ASSIGNMENT.match(word) and len(words) > 1:
            found.add(f"environment prefix {word.split('=', 1)[0]}=")
        elif word in _POSIX_COMMAND_WORDS:
            found.add(f"'{word}'")
    return sorted(found)


def _database_recipes(database: str) -> dict[tuple[str, int], tuple[str, list[str]]]:
    """Every recipe in ``make -p`` output: (file, first line) -> (target, recipe lines).

    The database names each recipe's own file and line after conditionals, templates and
    target-specific variables are resolved, which a reading of the Makefile text cannot.
    """
    recipes: dict[tuple[str, int], tuple[str, list[str]]] = {}
    lines = database.splitlines()
    target = ""
    index = 0
    while index < len(lines):
        line = lines[index]
        if line and not line.startswith(("#", "\t", " ")) and ":" in line:
            # The first colon followed by a blank or the line end, so a Windows target
            # such as C:/x/build/a.o keeps its drive.
            named = re.match(r"^(.*?):(?=\s|$)", line)
            target = named.group(1) if named else line.split(":", 1)[0]
        match = _DATABASE_RECIPE.match(line)
        if match is None:
            index += 1
            continue
        body: list[str] = []
        index += 1
        while index < len(lines) and lines[index].startswith("\t"):
            body.append(lines[index][1:])
            index += 1
        recipes.setdefault((match.group(1), int(match.group(2))), (target, body))
    return recipes


def _recipe_commands(body: list[str]) -> list[str]:
    commands: list[str] = []
    pending: list[str] = []
    for line in body:
        if line.endswith("\\"):
            pending.append(line[:-1])
            continue
        pending.append(line)
        commands.append(" ".join(pending))
        pending = []
    if pending:
        commands.append(" ".join(pending))
    return commands


class RecipeShellGuardTests(unittest.TestCase):
    """A recipe written for a POSIX sh refuses to run under the cmd.exe fallback (#368).

    mingw32-make runs recipes with cmd.exe when it finds no sh.exe on PATH. A recipe in
    sh syntax then fails with an unrelated error after a long build, or exits 0 having
    done nothing. Every such recipe names $(NK_REQUIRE_POSIX_SHELL) first, which stops
    Make before any line of it runs. The list comes from Make's own rule database, so a
    new POSIX recipe without the guard fails here, and so does a guard on a recipe that
    cmd.exe runs correctly (it would refuse a build that works, such as the player's
    package build, which has no sh).

    Two limits. The database holds only the conditional branches active on the host that
    runs the test, so a recipe in a Windows-only or Linux-only branch is checked on that
    host (hosted CI covers Linux; Windows runs are local). Commands a recipe takes from a
    multi-line `define` macro are classified with it; a single-line variable that expands
    to shell syntax is not.
    """

    make: ClassVar[str | None]
    recipes: ClassVar[dict[tuple[str, int], tuple[str, list[str]]]]
    macros: ClassVar[dict[str, str]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.make = shutil.which("mingw32-make") or shutil.which("make")
        cls.recipes = {}
        cls.macros = {}
        if not cls.make:
            return
        scratch = _make_safe_temp_dir("nakagawa-recipe-shell-")
        cls.addClassCleanup(shutil.rmtree, scratch, True)
        proc = _run_scratch_make(
            cls.make, "-p", "-q", "help",
            build_root=scratch / "build", log_dir=scratch / "logs",
        )
        if "# Finished Make data base" not in proc.stdout:
            raise AssertionError("make -p printed no rule database:\n" + proc.stderr[-4000:])
        cls.recipes = _database_recipes(proc.stdout)
        cls.macros = _database_macros(proc.stdout)

    def setUp(self) -> None:
        if not self.make:
            self.skipTest("GNU Make is required")

    def _posix_recipes(self) -> dict[tuple[str, int], tuple[str, list[str]]]:
        found = {}
        for where, (target, body) in self.recipes.items():
            direct = {c for command in _recipe_commands(body)
                      for c in posix_shell_constructs(command)}
            from_macros = {f"{c} (in {name})"
                           for name, command in _macro_commands("\n".join(body), self.macros)
                           for c in posix_shell_constructs(command)}
            constructs = sorted(direct | from_macros)
            if constructs:
                found[where] = (target, constructs)
        return found

    def test_classifier_separates_sh_syntax_from_cmd_safe_recipes(self) -> None:
        posix = (
            '@echo "ERROR: set NK_UI_CAPTURE_DIR"; exit 2',
            "if [ -f x ]; then echo y; fi",
            "SR_GPU_CAPTURE_TERMINAL_CASE=surface-lost $(GPU_CAPTURE_BIN)",
            '@test -n "$(REV)" || { echo no; exit 1; }',
            "@rc=0; $(BIN) || rc=$$?",
            "for f in a b; do echo $$f; done",
            "cat $(LOG) >/dev/null",
            "$(foreach s,$(NC_SOURCES),$(CC) -c $(s) &&) true",
        )
        cmd_safe = (
            '"$(PYTHON)" -c "import sys; [print(a) for a in sys.argv]" x',
            '"$(PYTHON)" tools/nk_clean.py $(if $(filter 1,$(CONFIRM)),--yes,)',
            "$(MAKE) BUILD_DIR=$(COSIM_DIR) clean",
            "$(if $(strip $(VULKAN_SDK)),,$(error No SDK; set VULKAN_SDK (e.g. C:/x)))",
            "@:",
            "$(CC) $(CFLAGS) -o $(BUILD_DIR)/a.exe a.c 2>&1",
            "$(BUILD_DIR)/coro_selftest.exe",
        )
        for command in posix:
            with self.subTest(command=command):
                self.assertNotEqual(posix_shell_constructs(command), [])
        for command in cmd_safe:
            with self.subTest(command=command):
                self.assertEqual(posix_shell_constructs(command), [])

    def test_every_posix_recipe_starts_with_the_guard(self) -> None:
        offenders = [
            f"{file}:{line}: {target} uses {', '.join(constructs)}"
            for (file, line), (target, constructs) in sorted(self._posix_recipes().items())
            if self.recipes[(file, line)][1][:1] != [POSIX_SHELL_GUARD]
        ]
        self.assertEqual(
            offenders, [],
            "these recipes need a POSIX sh but do not start with "
            f"{POSIX_SHELL_GUARD}, so the cmd.exe fallback runs them wrongly:\n"
            + "\n".join(offenders),
        )

    def test_guard_only_on_recipes_that_need_sh(self) -> None:
        posix = self._posix_recipes()
        guarded = [
            f"{file}:{line}: {target}"
            for (file, line), (target, body) in sorted(self.recipes.items())
            if POSIX_SHELL_GUARD in body and (file, line) not in posix
        ]
        self.assertEqual(
            guarded, [],
            f"{POSIX_SHELL_GUARD} refuses these recipes under cmd.exe, which runs them "
            "correctly:\n" + "\n".join(guarded),
        )
        self.assertTrue(posix, "the rule database listed no POSIX recipe; the parse is broken")

    def _scratch_run(self, *arguments: str, env: dict[str, str] | None = None
                     ) -> subprocess.CompletedProcess:
        assert self.make is not None
        scratch = _make_safe_temp_dir("nakagawa-recipe-shell-run-")
        self.addCleanup(shutil.rmtree, scratch, True)
        build_root, log_dir = scratch / "build", scratch / "logs"
        for variable, root in (("BUILD_ROOT", build_root), ("LOG_DIR", log_dir)):
            self.assertFalse(_reaches_checkout(root), f"{variable} reaches the checkout")
        return subprocess.run(
            [self.make, "--no-print-directory", *arguments, f"PYTHON={Path(sys.executable).as_posix()}",
             f"BUILD_ROOT={build_root.as_posix()}", f"LOG_DIR={log_dir.as_posix()}"],
            cwd=ROOT, capture_output=True, text=True, check=False, env=env,
        )

    def test_guard_stops_make_before_the_recipe_runs(self) -> None:
        # NK_RECIPE_SHELL=cmd.exe is what the Makefile derives on Windows when Make found
        # no sh; setting it here runs the guard on any host.
        proc = self._scratch_run("selftest-repeat", "NK_RECIPE_SHELL=cmd.exe",
                                 "SELFTEST_REPEAT=nk-recipe-shell-marker")
        self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("selftest-repeat needs a POSIX sh", proc.stderr)
        self.assertIn("docs/SETUP.md", proc.stderr)
        self.assertNotIn("nk-recipe-shell-marker", proc.stdout + proc.stderr)

    @unittest.skipUnless(os.name == "nt", "the cmd.exe fallback exists only on Windows")
    def test_without_sh_on_path_make_refuses_instead_of_misrunning(self) -> None:
        """The production failure: mingw32-make started from a PATH that has no sh.exe.

        Before the guard, `nk-ui-player-screens-capture` with no capture folder ran
        `echo "ERROR ..."; exit 2` under cmd.exe, which printed the line and exited 0,
        and a POSIX selftest ran its sh syntax under cmd.exe.
        """
        assert self.make is not None
        system_root = Path(os.environ.get("SystemRoot", r"C:\Windows"))
        path = [Path(self.make).parent, Path(sys.executable).parent,
                system_root / "System32", system_root]
        for folder in path:
            if (folder / "sh.exe").exists():
                self.skipTest(f"{folder} holds sh.exe; no PATH without sh is available")
        env = {key: value for key, value in os.environ.items() if key.upper() != "PATH"}
        env["PATH"] = os.pathsep.join(str(folder) for folder in path)
        # The two runs use a scratch root each, so their Make parses overlap.
        capture_run, guarded_run = _concurrently(
            lambda arguments: self._scratch_run(*arguments, env=env),
            [("nk-ui-player-screens-capture", "SDL3_TTF_AVAILABLE=yes", "NK_UI_CAPTURE_DIR="),
             ("selftest-repeat", "SELFTEST_REPEAT=nk-recipe-shell-marker")],
        )
        capture = capture_run.result()
        self.assertNotEqual(capture.returncode, 0, capture.stdout + capture.stderr)
        self.assertIn("set NK_UI_CAPTURE_DIR", capture.stderr)
        guarded = guarded_run.result()
        self.assertNotEqual(guarded.returncode, 0, guarded.stdout + guarded.stderr)
        self.assertIn("selftest-repeat needs a POSIX sh", guarded.stderr)
        self.assertNotIn("nk-recipe-shell-marker", guarded.stdout + guarded.stderr)


class BuildArtifactLifecycleTests(unittest.TestCase):
    """Structural and functional tests for clean, clean-fixtures, distclean, tidy, and clean-all targets.

    Every destructive goal runs through `_run_scratch_make` against a per-test scratch
    BUILD_ROOT and LOG_DIR, never against the checkout's own build/ and logs/. A
    developer's checkout holds private title builds, packages and run logs there, and
    an earlier revision of these tests ran `clean-all` against the checkout itself, so
    every suite run emptied that build/ tree.
    """

    make: ClassVar[str | None]
    makefile_text: ClassVar[str]

    @classmethod
    def setUpClass(cls) -> None:
        cls.make = shutil.which("mingw32-make") or shutil.which("make")
        cls.makefile_text = read_makefile(ROOT)

    def setUp(self) -> None:
        self.build_root = _scratch_build_root(self, "lifecycle")
        self.scratch = self.build_root.parent
        self.log_dir = self.scratch / "logs"

    def _lifecycle_make(self, *arguments: str) -> subprocess.CompletedProcess:
        if not self.make:
            self.skipTest("GNU Make is required")
        return _run_scratch_make(
            self.make, *arguments, build_root=self.build_root, log_dir=self.log_dir
        )

    @staticmethod
    def _plant(path: Path, text: str = "artifact") -> Path:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

    def test_makefile_declares_lifecycle_phony_targets(self) -> None:
        """Verify that clean-fixtures, tidy, and clean-all are declared as phony targets."""
        phony_match = re.search(r"^\.PHONY:\s*(.+)$", self.makefile_text, re.MULTILINE)
        self.assertIsNotNone(phony_match, "No .PHONY declaration found in Makefile")
        self.assertEqual(
            set(_matched(phony_match).group(1).split()),
            {"$(PUBLIC_TARGETS)", "$(INTERNAL_TARGETS)"},
            "The .PHONY declaration must consume the single-source target catalogs",
        )
        catalog_match = re.search(
            r"(?ms)^PUBLIC_TARGETS := \\\n(?P<targets>.*?)(?=^INTERNAL_TARGETS :=)",
            self.makefile_text,
        )
        self.assertIsNotNone(catalog_match, "No PUBLIC_TARGETS catalog found in Makefile")
        public_targets = set(_matched(catalog_match).group("targets").replace("\\", "").split())
        for target in sorted(DESTRUCTIVE_MAKE_GOALS):
            self.assertIn(target, public_targets, f"Target {target} missing from PUBLIC_TARGETS")

    def test_default_roots_are_the_checkout_build_and_logs_trees(self) -> None:
        """Without overrides the lifecycle roots are the checkout's own build/ and logs/."""
        self.assertRegex(self.makefile_text, r"(?m)^BUILD_ROOT \?= build$")
        self.assertRegex(self.makefile_text, r"(?m)^LOG_DIR +\?= logs$")
        self.assertRegex(self.makefile_text, r"(?m)^BUILD_DIR +\?= \$\(BUILD_ROOT\)/\$\(GAME_NAME\)$")

    def test_platform_ladder_fs_negative_waits_for_positive_image(self) -> None:
        match = re.search(
            r"^platform-ladder-fs-negative:\s*(?P<prerequisites>.*)$",
            self.makefile_text,
            re.MULTILINE,
        )
        self.assertIsNotNone(match, "Filesystem negative ladder target is missing")
        self.assertIn("platform-ladder-fs", _matched(match).group("prerequisites").split())

    def test_every_destructive_goal_deletes_only_beneath_the_named_roots(self) -> None:
        """Each lifecycle recipe must take every path it deletes from BUILD_ROOT, LOG_DIR or BUILD_DIR.

        A recipe that spells `build` or `logs/...` itself deletes the checkout's own
        tree whatever roots its caller names. That is how `clean-all` and
        `clean-fixtures` emptied a developer's real build/ and `tidy` removed their
        run logs whenever this suite ran. A dry run prints each recipe without
        executing it, so this pins the property for every goal at once.
        """
        prefix = self.scratch.as_posix()
        default_root = re.compile(r"(?<![\w./-])(?:build|logs)(?![\w.-])")
        goals = sorted(DESTRUCTIVE_MAKE_GOALS)
        runs = _concurrently(
            lambda goal: _run_scratch_make(
                cast(str, self.make), "-n", goal,
                f"BUILD_DIR={(_job_root(self.scratch, goal) / 'title').as_posix()}",
                build_root=_job_root(self.scratch, goal), log_dir=self.log_dir),
            goals,
        )
        for goal, run in zip(goals, runs, strict=True):
            with self.subTest(goal=goal):
                proc = run.result()
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                deletions = [line for line in proc.stdout.splitlines()
                             if "unlink" in line or "rmtree" in line]
                self.assertTrue(deletions, f"{goal} printed no deletion step:\n{proc.stdout}")
                for line in deletions:
                    self.assertIn(prefix, line, f"{goal} deletes outside the named roots: {line}")
                    stray = default_root.findall(line.replace(prefix, ""))
                    self.assertEqual(
                        stray, [],
                        f"{goal} names the checkout's own build/ or logs/ tree: {line}",
                    )

    def test_build_root_that_reaches_the_checkout_is_refused(self) -> None:
        """An overridden BUILD_ROOT may not be the checkout, an ancestor, or a non-build/ subtree.

        clean-all empties BUILD_ROOT, so a typo such as `BUILD_ROOT=.` or
        `BUILD_ROOT=src` would otherwise wipe sources or private inputs. The refusal
        happens at parse time, so it is probed with the information-only `help` goal:
        were the guard ever lost, the probe still deletes and creates nothing.
        """
        if not self.make:
            self.skipTest("GNU Make is required")
        refused = {
            ".": "the repository root or one of its ancestors",
            ROOT.parent.as_posix(): "the repository root or one of its ancestors",
            "src": "inside the checkout but outside its build tree",
            "place_game_here": "inside the checkout but outside its build tree",
        }
        accepted = ("build/nested", self.build_root.as_posix())
        # `help` writes nothing, so the probes share no state and overlap.
        runs = _concurrently(
            lambda value: subprocess.run(
                [cast(str, self.make), "--no-print-directory", "help", f"BUILD_ROOT={value}"],
                cwd=ROOT, capture_output=True, text=True, check=False,
            ),
            [*refused, *accepted],
        )
        for (value, reason), run in zip(refused.items(), runs, strict=False):
            with self.subTest(build_root=value):
                proc = run.result()
                self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn(reason, proc.stderr)
        for value, run in zip(accepted, runs[len(refused):], strict=True):
            with self.subTest(build_root=value):
                proc = run.result()
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_build_dir_that_reaches_the_checkout_is_refused(self) -> None:
        """An overridden BUILD_DIR may not be the checkout, an ancestor, or a non-build/ subtree.

        `make clean BUILD_DIR=<x>` deletes <x>, so `BUILD_DIR=.` or `BUILD_DIR=src` would
        wipe sources or private inputs exactly as `BUILD_ROOT=.` would. The probe is
        `-n clean`: the refusal happens while Make parses, before the profile records
        are written, so a held guard writes nothing at all. Were it lost, the dry run
        would still delete nothing (it prints the deletion), though the parse would
        write profile entries into the named directory.
        """
        if not self.make:
            self.skipTest("GNU Make is required")
        refused = {
            ".": "the repository root or one of its ancestors",
            ROOT.as_posix(): "the repository root or one of its ancestors",
            "src": "inside the checkout but outside its build tree",
            "place_game_here": "inside the checkout but outside its build tree",
        }
        runs = _concurrently(
            lambda case: _run_scratch_make(
                cast(str, self.make), "-n", "clean", f"BUILD_DIR={case[1]}",
                build_root=_job_root(self.scratch, case[0]), log_dir=self.log_dir),
            list(enumerate(refused)),
        )
        for (value, reason), run in zip(refused.items(), runs, strict=True):
            with self.subTest(build_dir=value):
                proc = run.result()
                self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn(f"BUILD_DIR '{value}' is {reason}", proc.stderr)
                self.assertNotIn("rmtree", proc.stdout)

    def test_game_name_that_leaves_the_build_root_is_refused(self) -> None:
        """A GAME_NAME that is a path, or only dots, is refused before the default BUILD_DIR forms.

        The default BUILD_DIR is BUILD_ROOT/GAME_NAME, and `make clean` deletes it
        wholesale, so `GAME_NAME=..` would name the checkout itself (and `../src` the
        sources) while the BUILD_DIR scope check, which runs only for an overridden
        BUILD_DIR, never looked. The probe is a dry run with NK_INFO_ONLY=1, so a lost
        guard still deletes nothing and the parse-time mkdir does not run.
        """
        if not self.make:
            self.skipTest("GNU Make is required")
        refused = ("..", ".", "...", "../src", "..\\src", "a/b", "C:x")
        # NK_INFO_ONLY keeps the parse from writing, so the cases share no state and overlap.
        runs = _concurrently(
            lambda value: self._lifecycle_make("-n", "clean", "NK_INFO_ONLY=1", f"GAME_NAME={value}"),
            [*refused, "my.game-1"],
        )
        for value, run in zip(refused, runs, strict=False):
            with self.subTest(game_name=value):
                proc = run.result()
                self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn(f"GAME_NAME '{value}' is not a title name", proc.stderr)
                self.assertNotIn("rmtree", proc.stdout)
        proc = runs[-1].result()
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn(f"{self.build_root.as_posix()}/my.game-1", proc.stdout)

    def _build_dir_refusal(self, goal: str, build_dir: str) -> subprocess.CompletedProcess:
        """A dry run of ``goal`` whose BUILD_DIR names the whole build root.

        NK_INFO_ONLY=1 keeps the parse from writing anything: no parse-time mkdir and no
        profile stamp. The spellings of the checkout's build/ tree would otherwise be
        written into while the probe runs, were the guard ever lost. The refusal itself
        happens at parse time and needs none of those writes.
        """
        return _run_scratch_make(
            cast(str, self.make), "-n", goal, "NK_INFO_ONLY=1", f"BUILD_DIR={build_dir}",
            build_root=self.build_root, log_dir=self.log_dir,
        )

    def test_clean_refuses_every_spelling_of_the_checkout_build_root(self) -> None:
        """`clean` and `clean-all` refuse a BUILD_DIR that is the checkout's whole build/ tree.

        The default build root is the checkout's build/, and a scratch BUILD_ROOT leaves
        it in place, so `make clean BUILD_DIR=build` would delete every title's build
        whatever BUILD_ROOT names. Each spelling is compared as a normalized path, and the
        refusal names BUILD_DIR as the variable to change.
        """
        if not self.make:
            self.skipTest("GNU Make is required")
        spellings = [
            "build", "build/", "./build", "build\\", ".\\build",
            (ROOT / "build").as_posix(), (ROOT / "build").as_posix() + "/", str(ROOT / "build"),
        ]
        if os.name == "nt":
            spellings.append((ROOT / "build").as_posix().upper())
        # NK_INFO_ONLY keeps each dry run from writing, so the cases share no state and overlap.
        cases = [(goal, value) for goal in ("clean", "clean-all") for value in spellings]
        runs = _concurrently(lambda case: self._build_dir_refusal(*case), cases)
        for (goal, value), run in zip(cases, runs, strict=True):
            with self.subTest(goal=goal, build_dir=value):
                proc = run.result()
                self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn(f"BUILD_DIR '{value}' is the whole build root", proc.stderr)
                self.assertNotIn("rmtree", proc.stdout)

    def test_clean_refuses_every_spelling_of_the_build_root_it_names(self) -> None:
        """A BUILD_DIR equal to an overridden BUILD_ROOT is the whole root, so it is refused.

        `make clean BUILD_DIR=$(BUILD_ROOT)` deletes the root and every title beneath it,
        whichever way the caller spells the path.
        """
        if not self.make:
            self.skipTest("GNU Make is required")
        root = self.build_root.as_posix()
        spellings = [root, root + "/", root + "/.", root + "/sub/..", str(self.build_root)]
        if os.name == "nt":
            spellings.append(root.upper())
        # NK_INFO_ONLY keeps each dry run from writing, so the cases share no state and overlap.
        cases = [(goal, value) for goal in ("clean", "clean-all") for value in spellings]
        runs = _concurrently(lambda case: self._build_dir_refusal(*case), cases)
        for (goal, value), run in zip(cases, runs, strict=True):
            with self.subTest(goal=goal, build_dir=value):
                proc = run.result()
                self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn(f"BUILD_DIR '{value}' is the whole build root", proc.stderr)
                self.assertNotIn("rmtree", proc.stdout)

    def test_clean_still_cleans_a_per_title_build_dir_beneath_the_root(self) -> None:
        """A per-title BUILD_DIR beneath BUILD_ROOT is not the root and still cleans."""
        if not self.make:
            self.skipTest("GNU Make is required")
        title = self.build_root / "title"
        self._plant(title / "title.o", "object")
        sibling = self._plant(self.build_root / "other-title" / "keep.o")

        proc = self._lifecycle_make("clean", f"BUILD_DIR={self.build_root.as_posix()}/./title/")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertFalse(title.exists(), "clean did not remove the per-title build directory")
        self.assertTrue(sibling.is_file(), "clean removed another title's build tree")
        self.assertTrue(self.build_root.is_dir(), "clean removed the build root itself")

    def test_clean_still_cleans_a_scratch_build_root_and_its_own_title_dir(self) -> None:
        """A scratch BUILD_ROOT is accepted as the root, and its default title directory cleans."""
        if not self.make:
            self.skipTest("GNU Make is required")
        other = self.scratch / "other-root"
        title = other / "scratchgame"
        self._plant(title / "title.o", "object")
        sibling = self._plant(other / "other-title" / "keep.o")

        proc = _run_scratch_make(
            self.make, "clean", "GAME_NAME=scratchgame",
            build_root=other, log_dir=self.log_dir,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertFalse(title.exists(), "clean did not remove the scratch root's title directory")
        self.assertTrue(sibling.is_file(), "clean removed another title's build tree")
        self.assertTrue(other.is_dir(), "clean removed the scratch build root itself")

    def test_build_dir_outside_the_checkout_is_accepted(self) -> None:
        """A BUILD_DIR outside the checkout passes the scope check and is the one named.

        Only a scratch path is probed. A BUILD_DIR accepted beneath the checkout's build/
        is not run here: the parse would write its profile entries into the checkout's
        build/ tree, which is exactly what this suite must not do.
        """
        if not self.make:
            self.skipTest("GNU Make is required")
        outside = self.build_root / "outside-title"
        proc = self._lifecycle_make("-n", "clean", f"BUILD_DIR={outside.as_posix()}")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn(outside.as_posix(), proc.stdout)

    def test_build_root_with_a_space_fails_closed(self) -> None:
        if not self.make:
            self.skipTest("GNU Make is required")
        proc = subprocess.run(
            [self.make, "--no-print-directory", "help",
             f"BUILD_ROOT={self.build_root.as_posix()} extra"],
            cwd=ROOT, capture_output=True, text=True, check=False,
        )
        self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("BUILD_ROOT", proc.stderr)
        self.assertIn("contains a space", proc.stderr)

    def test_checkout_scope_refusal_outranks_the_space_refusal(self) -> None:
        """A spaced root that reaches the checkout is refused for the checkout, not the space.

        A checkout may live under a path with spaces, so its parent -- the root a
        typo most plausibly names -- is spaced too. When the space refusal ran first
        it hid the safety reason, which is how the relocated-clone check failed. The
        spellings below carry a space wherever the checkout lives, so the order is
        pinned in every checkout; tools/test_relocated_clone.py repeats it from a
        genuinely spaced checkout. A spaced root inside build/ or outside the
        checkout is still refused for its space.
        """
        if not self.make:
            self.skipTest("GNU Make is required")
        cases = {
            "x y/..": "the repository root or one of its ancestors",
            "src/x y": "inside the checkout but outside its build tree",
            "build/x y": "contains a space",
            f"{self.scratch.as_posix()}/x y": "contains a space",
        }
        for value, reason in cases.items():
            with self.subTest(build_root=value):
                proc = subprocess.run(
                    [self.make, "--no-print-directory", "help", f"BUILD_ROOT={value}"],
                    cwd=ROOT, capture_output=True, text=True, check=False,
                )
                self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn(reason, proc.stderr)
                if reason != "contains a space":
                    self.assertNotIn("contains a space", proc.stderr)

    def test_clean_removes_specified_build_dir(self) -> None:
        """make clean BUILD_DIR=<target> must remove the specified directory without touching other paths."""
        target_dir = self.build_root / "clean-target"
        self._plant(target_dir / "sample_artifact.o", "dummy")
        sibling = self._plant(self.build_root / "other-title" / "keep.o")

        proc = self._lifecycle_make("clean", f"BUILD_DIR={target_dir.as_posix()}")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertFalse(target_dir.exists(), f"Target dir {target_dir} was not cleaned")
        self.assertTrue(sibling.is_file(), "clean removed another title's build tree")

    def test_clean_fixtures_removes_fixture_subdirs(self) -> None:
        """make clean-fixtures must remove the smoke, cosim, oracle and verify trees under BUILD_ROOT."""
        fixture_dirs = [
            self.build_root / name
            for name in ("production-smoke", "production-smoke-gap", "cosim",
                         "nakagawa_psp_oracle", "vfpu_oracle", "portable-core",
                         "verify", "link",
                         # The display smoke and platform ladder gates, the snapshot runner,
                         # the form sweep and each cosimulation lane (mk/cosim_snapshot.mk)
                         # build their own fixture trees beneath BUILD_ROOT too.
                         "display-smoke-v1", "platform-ladder", "snapshot", "form-sweep",
                         "cosim-split", "cosim-opt", "cosim-llvm", "cosim-llvm-mutants",
                         "cosim-promoted", "cosim-resume")
        ]
        for fdir in fixture_dirs:
            self._plant(fdir / "artifact.tmp", "tmp")
        title_build = self._plant(self.build_root / "private-title" / "title.exe")

        proc = self._lifecycle_make("clean-fixtures")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        for fdir in fixture_dirs:
            self.assertFalse(fdir.exists(), f"Fixture directory {fdir} was not cleaned")
        self.assertTrue(title_build.is_file(), "clean-fixtures removed a title build tree")

    def test_distclean_and_tidy_preserve_binaries_while_cleaning_objects_and_ephemeral_logs(self) -> None:
        """distclean and tidy must preserve .exe and .pdb while removing .o, .d, and ephemeral logs."""
        for goal in ("distclean", "tidy"):
            with self.subTest(goal=goal):
                test_dir = self.build_root / goal
                exe_file = self._plant(test_dir / "mygame.exe", "binary")
                pdb_file = self._plant(test_dir / "mygame.pdb", "symbols")
                obj_file = self._plant(test_dir / "mygame.o", "object")
                dep_file = self._plant(test_dir / "mygame.d", "deps")
                ephemeral_logs = [self._plant(self.log_dir / name, "ephemeral log")
                                  for name in EPHEMERAL_LOG_NAMES]
                evidence_log = self._plant(self.log_dir / "oracle_run.log", "evidence")

                proc = self._lifecycle_make(goal, f"BUILD_DIR={test_dir.as_posix()}")
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertTrue(exe_file.is_file(), f"{goal} deleted .exe")
                self.assertTrue(pdb_file.is_file(), f"{goal} deleted .pdb")
                self.assertFalse(obj_file.exists(), f"{goal} did not delete .o")
                self.assertFalse(dep_file.exists(), f"{goal} did not delete .d")
                for log in ephemeral_logs:
                    self.assertFalse(log.exists(), f"{goal} did not clean ephemeral log {log.name}")
                self.assertTrue(evidence_log.is_file(), f"{goal} deleted a non-ephemeral log")

    def test_clean_all_cleans_all_build_subdirs_and_ephemeral_logs(self) -> None:
        """clean-all must remove everything under BUILD_ROOT and the ephemeral build logs."""
        sub_a = self._plant(self.build_root / "test_sub_a" / "test.bin", "a").parent
        sub_b = self._plant(self.build_root / "test_sub_b" / "test.bin", "b").parent
        loose = self._plant(self.build_root / "loose.bin")
        recomp_log = self._plant(self.log_dir / "recomp_err.log", "err")

        proc = self._lifecycle_make("clean-all")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertFalse(sub_a.exists(), f"Subdir {sub_a} was not cleaned by clean-all")
        self.assertFalse(sub_b.exists(), f"Subdir {sub_b} was not cleaned by clean-all")
        self.assertFalse(loose.exists(), f"File {loose} was not cleaned by clean-all")
        self.assertEqual(list(self.build_root.iterdir()), [], "clean-all left BUILD_ROOT populated")
        self.assertFalse(recomp_log.exists(), f"Log {recomp_log} was not cleaned by clean-all")

    def test_build_dir_with_a_space_fails_closed_before_any_recipe_runs(self) -> None:
        """A BUILD_DIR Make cannot name must be refused, not silently fragmented.

        Before the guard, Make split the whitespace-bearing target name derived
        from BUILD_DIR into several targets: `clean` removed the FIRST fragment --
        a directory the caller never named -- and the parse-time mkdir created
        directories named after the remaining fragments in the repository root.
        """
        victim = self.build_root / "guard-victim"
        keep = self._plant(victim / "keep.o", "object")
        spaced = victim.as_posix() + " extra"
        proc = self._lifecycle_make("clean", f"BUILD_DIR={spaced}")
        self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("contains a space", proc.stdout + proc.stderr)
        self.assertIn("NK_BUILD_ROOT", proc.stdout + proc.stderr)
        self.assertTrue(keep.is_file(), "clean removed a path outside the named BUILD_DIR")
        # The refused run must not leave Make-fragment directories behind either.
        self.assertFalse(
            (ROOT / "spaces").exists(),
            "a refused BUILD_DIR created a spaces/ tree in the repository root",
        )

    def test_clean_targets_never_delete_protected_paths(self) -> None:
        protected_dirs = [
            ROOT / "assets",
            ROOT / "tests" / "fixtures",
            ROOT / "src",
            ROOT / "tools",
            ROOT / "docs",
        ]
        for pdir in protected_dirs:
            self.assertTrue(pdir.is_dir(), f"Protected directory {pdir} must exist")

        # A non-ephemeral log beside the ephemeral ones must survive every clean target.
        evidence_log = self._plant(self.log_dir / "evidence_run_test.log", "evidence data")

        proc = self._lifecycle_make("clean-all")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

        self.assertTrue(evidence_log.is_file(), "clean-all deleted non-ephemeral evidence log")
        for pdir in protected_dirs:
            self.assertTrue(pdir.is_dir(), f"Protected directory {pdir} was compromised")


class MachinePortabilityTests(unittest.TestCase):
    """Regression and structural tests for machine and toolchain portability."""

    make: ClassVar[str | None]

    @classmethod
    def setUpClass(cls) -> None:
        cls.make = shutil.which("mingw32-make") or shutil.which("make")

    def test_vulkan_sdk_discovery_in_makefile_resolves_when_unset(self) -> None:
        """When VULKAN_SDK is not explicitly set, Makefile discovers it dynamically via tools/vulkan_sdk.py."""
        if not self.make:
            self.skipTest("GNU Make is required")
        proc = subprocess.run(
            [self.make, "--no-print-directory", "compiler-info",
             f"BUILD_ROOT={_scratch_build_root(self, 'vulkan-info').as_posix()}"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("CFLAGS=", proc.stdout)
        if os.name == "nt":
            self.assertIn("Include", proc.stdout)
        else:
            # Linux uses the system Vulkan loader and headers: an unset SDK must
            # not leave a dangling -I/Include in the compiler flags.
            self.assertNotIn("-I/Include", proc.stdout)

    def test_mem_debug_nm_discovery_prefers_environment_and_path(self) -> None:
        """find_nm in mem_debug.py must probe the NM environment variable and PATH before hardcoded paths.

        PATH is walked for absolute entries only (``_nm_on_path``), never through a bare
        ``shutil.which("nm")`` that Windows resolves in the working directory first;
        tools/test_mem_debug.py covers the behaviour.
        """
        mem_debug_text = (ROOT / "tools" / "mem_debug.py").read_text(encoding="utf-8")
        self.assertIn("os.environ.get(\"NM\")", mem_debug_text)
        self.assertIn("_nm_on_path()", mem_debug_text)
        self.assertNotIn("shutil.which(\"nm\")", mem_debug_text)

    def test_copy_build_assets_script_has_toolchain_discovery_fallback(self) -> None:
        """copy_build_assets.ps1 must attempt compiler toolchain discovery if SDL3.dll is absent from local dirs."""
        script_text = (ROOT / "tools" / "copy_build_assets.ps1").read_text(encoding="utf-8")
        self.assertIn("Get-Command gcc", script_text)
        self.assertIn("SDL3.dll", script_text)

    def test_sdl3_discovery_in_makefile_records_identity_and_version(self) -> None:
        """Makefile compiler-info must discover and report SDL3_DIR, SDL3_PROVIDER, and SDL3_VERSION."""
        if not self.make:
            self.skipTest("GNU Make is required")
        proc = subprocess.run(
            [self.make, "--no-print-directory", "compiler-info",
             f"BUILD_ROOT={_scratch_build_root(self, 'sdl3-info').as_posix()}"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("SDL3_DIR=", proc.stdout)
        self.assertIn("SDL3_PROVIDER=", proc.stdout)
        self.assertIn("SDL3_VERSION=", proc.stdout)
        msys_prefix = os.environ.get("MSYS_PATH")
        if msys_prefix:
            msys_root = Path(msys_prefix).parent if Path(msys_prefix).name.lower() == "bin" else Path(msys_prefix)
        else:
            msys_root = Path(r"C:\msys64\ucrt64")
        if os.name == "nt" and (msys_root / "include" / "SDL3" / "SDL.h").is_file():
            self.assertIn("SDL3_PROVIDER=msys2_ucrt64", proc.stdout)
            self.assertIn(f"SDL3_DIR={msys_root.as_posix()}", proc.stdout)

    def test_sdl3_search_flags_precede_vulkan_sdk_in_makefile(self) -> None:
        """SDL3 include and library flags must precede Vulkan SDK flags in CFLAGS, PLAYER_INCLUDES, and LDFLAGS."""
        makefile_text = read_makefile(ROOT)
        cflags_match = re.search(r"CFLAGS\s*\?=\s*([^\r\n]+)", makefile_text)
        self.assertIsNotNone(cflags_match, "CFLAGS must be defined")
        cflags = _matched(cflags_match).group(1)
        self.assertIn("$(SDL3_INC_FLAGS)", cflags)
        sdl3_cflags_pos = cflags.index("$(SDL3_INC_FLAGS)")
        # CFLAGS carries the Vulkan include flags through VULKAN_INC_FLAGS, whose
        # Windows definition derives from $(VULKAN_SDK); the path stays quoted so
        # a spaced SDK root remains a single shell word (#368).
        self.assertRegex(
            makefile_text, r'VULKAN_INC_FLAGS\s*:=\s*-I"\$\(VULKAN_SDK\)/Include'
        )
        vulkan_cflags_pos = cflags.index("$(VULKAN_INC_FLAGS)")
        self.assertLess(sdl3_cflags_pos, vulkan_cflags_pos, "SDL3 includes must precede Vulkan SDK in CFLAGS")

        ldflags_match = re.search(r"LDFLAGS\s*\?=\s*([^\r\n]+)", makefile_text)
        self.assertIsNotNone(ldflags_match, "LDFLAGS must be defined")
        ldflags = _matched(ldflags_match).group(1)
        self.assertIn("$(SDL3_LDFLAGS)", ldflags)
        sdl3_ld_pos = ldflags.index("$(SDL3_LDFLAGS)")
        vulkan_ld_pos = ldflags.index('-L"$(VULKAN_SDK)')
        self.assertLess(sdl3_ld_pos, vulkan_ld_pos, "SDL3 lib flags must precede Vulkan SDK in LDFLAGS")

        player_inc_match = re.search(r"PLAYER_INCLUDES\s*:=\s*([^\r\n]+)", makefile_text)
        self.assertIsNotNone(player_inc_match, "PLAYER_INCLUDES must be defined")
        player_inc = _matched(player_inc_match).group(1)
        self.assertIn("$(SDL3_INC_FLAGS)", player_inc)
        sdl3_pinc_pos = player_inc.index("$(SDL3_INC_FLAGS)")
        vulkan_pinc_pos = player_inc.index("$(PLAYER_VULKAN_INC)")
        self.assertLess(sdl3_pinc_pos, vulkan_pinc_pos, "SDL3 includes must precede Vulkan SDK in PLAYER_INCLUDES")

    def test_sdl3_discovery_fails_closed_with_actionable_remediation(self) -> None:
        """An invalid or absent SDL3 must stop the SDL3-linking targets with install instructions.

        The guard sits on the targets that link -lSDL3 (compile, player); portable runtime
        objects build without SDL3, so the guard itself is exercised here.
        """
        if not self.make:
            self.skipTest("GNU Make is required")
        makefile_text = read_makefile(ROOT)
        self.assertRegex(makefile_text, r"(?m)^compile:.*\| sdl3-check$")
        self.assertRegex(makefile_text, r"(?m)^\$\(PLAYER_EXE\): \| player-vulkan-check sdl3-check$")
        proc = subprocess.run(
            [self.make, "--no-print-directory", "sdl3-check", "SDL3_DIR=C:/nonexistent_sdl3_repro_test",
             f"BUILD_ROOT={_scratch_build_root(self, 'sdl3-absent').as_posix()}"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertNotEqual(proc.returncode, 0, "Build must fail closed when SDL3 is absent")
        combined_output = proc.stdout + proc.stderr
        self.assertIn("pacman -S mingw-w64-ucrt-x86_64-sdl3", combined_output)
        self.assertNotIn("fatal error: SDL3", combined_output, "Must fail at discovery phase before compiler execution")

    @unittest.skipUnless(os.name == "nt", "only the Windows links use the delay library")
    def test_the_sdl_delay_library_reads_the_library_that_was_found(self) -> None:
        """#6168: an SDL3 folder can keep its import library in lib/x64 and call it SDL3.lib."""
        if not self.make:
            self.skipTest("GNU Make is required")
        root = _scratch_build_root(self, "sdl3-delay")
        library = root / "SDL3 dev" / "lib" / "x64" / "SDL3.lib"
        header = root / "SDL3 dev" / "include" / "SDL3" / "SDL.h"
        for path in (library, header):
            path.parent.mkdir(parents=True)
            path.write_bytes(b"")
        proc = subprocess.run(
            [self.make, "-n", "--no-print-directory", f"{root.as_posix()}/nk_sdl_delay.a",
             f"BUILD_ROOT={root.as_posix()}", f"SDL3_DIR={(root / 'SDL3 dev').as_posix()}"],
            cwd=ROOT, capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn(f'--sdl-delay-lib "{library.as_posix()}"', proc.stdout)

    def test_copy_build_assets_supports_explicit_sdl3_dll_path(self) -> None:
        """copy_build_assets.ps1 must declare Sdl3DllPath parameter and Makefile must pass SDL3_DLL."""
        script_text = (ROOT / "tools" / "copy_build_assets.ps1").read_text(encoding="utf-8")
        self.assertIn("[string]$Sdl3DllPath", script_text)
        self.assertIn("Copy-Item $Sdl3DllPath", script_text)

        makefile_text = read_makefile(ROOT)
        self.assertIn("-Sdl3DllPath \"$(SDL3_DLL)\"", makefile_text)

    def test_copy_build_assets_helper_is_a_tools_script_everywhere_it_is_named(self) -> None:
        """The post-link asset copy helper is tools/copy_build_assets.ps1.

        The Makefile step, the publication policy and the PowerShell debt
        inventory are the three places that resolve the helper by path. If any
        of them still names the repository root, `make compile` stops staging
        SDL3, the runtime DLLs and font/ without saying so.
        """
        helper = ROOT / "tools" / "copy_build_assets.ps1"
        self.assertTrue(helper.is_file(), "tools/copy_build_assets.ps1 is missing")
        self.assertFalse(
            (ROOT / "copy_build_assets.ps1").exists(),
            "the helper still exists at the repository root",
        )

        makefile_text = read_makefile(ROOT)
        self.assertIn(
            "$(POWERSHELL) -NoProfile -ExecutionPolicy Bypass -File tools/copy_build_assets.ps1",
            makefile_text,
        )
        self.assertNotIn(
            "-File copy_build_assets.ps1", makefile_text,
            "the Makefile asset copy step still names the repository root",
        )

        policy = json.loads(
            (ROOT / "assets" / "public_source_profile.json").read_text(encoding="utf-8"))
        self.assertIn("tools/copy_build_assets.ps1", policy["include_paths"])
        self.assertNotIn(
            "copy_build_assets.ps1", policy["include_paths"],
            "the public source profile still publishes the repository root path",
        )

        import publish_audit

        self.assertIn("tools/copy_build_assets.ps1",
                      publish_audit.POWERSHELL_SILENTLY_CONTINUE_INVENTORY)
        self.assertNotIn("copy_build_assets.ps1",
                         publish_audit.POWERSHELL_SILENTLY_CONTINUE_INVENTORY)


    def test_powershell_debt_inventory_is_enforced_per_script(self) -> None:
        """Each script keeps its own SilentlyContinue ceiling; the total is their sum."""
        import tempfile

        import publish_audit

        inventory = publish_audit.POWERSHELL_SILENTLY_CONTINUE_INVENTORY
        self.assertEqual(sum(inventory.values()),
                         publish_audit.DEBT_BUDGETS["powershell_silently_continue"])
        # The repo-wide case below is only meaningful if git actually lists the scripts;
        # _debt_budget_findings falls back to an empty path list when git fails.
        import subprocess
        tracked_scripts = subprocess.run(
            ["git", "ls-files", "*.ps1"], cwd=ROOT, capture_output=True, text=True, check=True,
        ).stdout.split()
        self.assertTrue(set(inventory) <= set(tracked_scripts),
                        "every inventoried script must be a tracked .ps1 the audit inspects")
        self.assertEqual(
            [f for f in publish_audit._debt_budget_findings() if "SilentlyContinue" in f.detail],
            [],
        )
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            (root / "tools").mkdir()
            (root / "tools" / "copy_build_assets.ps1").write_text(
                "$ErrorActionPreference = 'SilentlyContinue'\n" * 4, encoding="utf-8")
            (root / "unlisted.ps1").write_text(
                "Get-Item x -ErrorAction SilentlyContinue\n", encoding="utf-8")
            findings = publish_audit._debt_budget_findings(
                root, ["tools/copy_build_assets.ps1", "unlisted.ps1"])
        flagged = {f.path for f in findings if "SilentlyContinue" in f.detail}
        self.assertEqual(flagged, {"tools/copy_build_assets.ps1", "unlisted.ps1"})

    def test_the_manager_keeps_its_powershell_debt_ceiling_under_tools(self) -> None:
        """The manager's SilentlyContinue ceiling belongs to tools/nk_manager.ps1 and to no other path.

        A copy left at the repository root, where the script used to live, has no allowance.
        """
        import tempfile

        import publish_audit

        self.assertNotIn("nk_manager.ps1", publish_audit.POWERSHELL_SILENTLY_CONTINUE_INVENTORY)
        self.assertEqual(publish_audit.POWERSHELL_SILENTLY_CONTINUE_MOVES, {}, "no script is moving")
        ceiling = publish_audit.POWERSHELL_SILENTLY_CONTINUE_INVENTORY["tools/nk_manager.ps1"]
        line = "Get-Item x -ErrorAction SilentlyContinue\n"

        def flagged(files: dict[str, int]) -> set[str]:
            with tempfile.TemporaryDirectory() as scratch:
                root = Path(scratch)
                (root / "tools").mkdir()
                for rel, uses in files.items():
                    (root / rel).write_text(line * uses, encoding="utf-8")
                findings = publish_audit._debt_budget_findings(root, sorted(files))
            return {f.path for f in findings if "SilentlyContinue" in f.detail}

        self.assertEqual(flagged({"tools/nk_manager.ps1": ceiling}), set())
        self.assertEqual(flagged({"tools/nk_manager.ps1": ceiling + 1}), {"tools/nk_manager.ps1"})
        self.assertEqual(flagged({"tools/other_manager.ps1": 1}), {"tools/other_manager.ps1"})
        self.assertEqual(flagged({"nk_manager.ps1": 1}), {"nk_manager.ps1"})
        self.assertEqual(flagged(dict(publish_audit.POWERSHELL_SILENTLY_CONTINUE_INVENTORY)), set())

    def test_no_tracked_file_names_the_root_level_copy_build_assets_path(self) -> None:
        """A relocation is complete only when nothing still names the old path.

        Every tracked mention of the helper must carry its `tools/` directory,
        so a reader and every tool that resolves the path land on the same
        file. The generated inventories are the only records allowed to lag;
        the maintainer regenerates those with provenance-refresh.
        """
        # A mention is qualified when its `tools` directory component sits
        # immediately before it, in plain path form (`tools/...`) or in the
        # `ROOT / "tools" / "..."` form the tree-wide Python tests use.
        mention = re.compile(r"copy_build_assets\.ps1")
        qualified = re.compile(r"tools[\"'\\ /]*$")
        # The generated inventories are rewritten by provenance-refresh, and this
        # module has to name the old path in order to assert that nothing else does.
        allowed = {
            "assets/public_provenance_ledger.json",
            "PUBLIC_EXPORT.json",
            "docs/provenance/MODIFIED_FILE_NOTICES.json",
            "tools/test_build_truth.py",
        }
        if shutil.which("git") is None:
            self.skipTest("git is required to enumerate the tracked tree")
        listing = subprocess.run(
            ["git", "-C", str(ROOT), "ls-files", "-z"],
            capture_output=True, text=True, check=True).stdout
        offenders = []
        for entry in sorted(filter(None, listing.split("\0"))):
            if entry in allowed:
                continue
            try:
                text = (ROOT / entry).read_text(encoding="utf-8")
            except (OSError, UnicodeDecodeError):
                continue
            for match in mention.finditer(text):
                window = text[max(0, match.start() - 32):match.start()]
                if not qualified.search(window):
                    offenders.append(entry)
                    break
        self.assertEqual(
            offenders, [],
            "these tracked files still name the root-level copy_build_assets.ps1 path",
        )

    #: Records that keep the paths of their day: the generated inventories (the admission
    #: rewrites them), the reviewed history audit, and archived documents.
    _RELOCATION_RECORDS = frozenset({
        "assets/public_provenance_ledger.json",
        "PUBLIC_EXPORT.json",
        "assets/history_audit_reviewed.json",
    })

    def _tracked_texts(self, allowed: frozenset[str]) -> list[tuple[str, str]]:
        if shutil.which("git") is None:
            self.skipTest("git is required to enumerate the tracked tree")
        listing = subprocess.run(
            ["git", "-C", str(ROOT), "ls-files", "-z"],
            capture_output=True, text=True, check=True).stdout
        texts = []
        for entry in sorted(filter(None, listing.split("\0"))):
            if entry in allowed or entry in self._RELOCATION_RECORDS or entry.startswith("docs/archive/"):
                continue
            try:
                texts.append((entry, (ROOT / entry).read_text(encoding="utf-8")))
            except (OSError, UnicodeDecodeError):
                continue
        return texts

    def test_no_tracked_file_names_the_root_level_manager_path(self) -> None:
        """nk_manager.ps1 lives in tools/; nk.ps1 at the root is the entry point that calls it.

        Every tracked mention carries the `tools` directory, as for copy_build_assets.ps1
        above, so a command copied from a document runs and every tool resolves the same file.
        """
        self.assertTrue((ROOT / "tools" / "nk_manager.ps1").is_file())
        self.assertFalse((ROOT / "nk_manager.ps1").exists(), "a copy at the root would shadow the move")
        self.assertIn('$Manager = Join-Path $RepoRoot "tools\\nk_manager.ps1"',
                      (ROOT / "nk.ps1").read_text(encoding="utf-8-sig"))
        mention = re.compile(r"nk_manager\.ps1")
        # Qualified: `tools/...`, `tools\...`, `ROOT / "tools" / "..."`, or a line of a
        # directory tree, which names a file by its position.
        qualified = re.compile(r"(?:tools[\"'\\ /]*|[└├]── )$")
        # These name the bare file on purpose: a file-name comparison, a scratch file in a
        # temporary folder, and the assertions that the root path has no rule left.
        allowed = frozenset({
            "tools/test_progress_evidence.py",
            "tools/test_publish_audit.py",
            "tools/test_build_truth.py",
        })
        offenders = []
        for entry, text in self._tracked_texts(allowed):
            for match in mention.finditer(text):
                if not qualified.search(text[max(0, match.start() - 32):match.start()]):
                    offenders.append(f"{entry}:{text.count(chr(10), 0, match.start()) + 1}")
                    break
        self.assertEqual(offenders, [], "these tracked files still name the root-level nk_manager.ps1 path")

    def test_no_tracked_file_names_the_root_level_fixtures_folder(self) -> None:
        """The fixture tree lives in tests/fixtures/; nothing names one of its folders at the root.

        The folder names come from the tree itself, so a new fixture folder is covered without
        an edit here. `build/fixtures/` is a build output folder and is not the tree.
        """
        tree = ROOT / "tests" / "fixtures"
        self.assertFalse((ROOT / "fixtures").exists(), "the root fixtures/ folder came back")
        folders = sorted(child.name for child in tree.iterdir() if child.is_dir())
        self.assertGreaterEqual(len(folders), 20, "the fixture tree is missing")
        names = "|".join(re.escape(name) for name in folders)
        # fixtures/<folder>, fixtures\<folder>, the pathlib form "fixtures" / "<folder>" and the
        # module form fixtures.<folder>.
        mention = re.compile(rf"""fixtures(?:[/\\]+|["']\s*/\s*["']|\.)(?:{names})\b""")
        qualified = re.compile(r"""(?:tests(?:[/\\]+|["']\s*/\s*["'])|build[/\\]+|["']build["']\s*/\s*["']|[\w.-])$""")
        # These name the old folder on purpose, to assert that it has no rule left.
        allowed = frozenset({
            "tools/test_admit_paths.py",
            "tools/test_provenance_ledger.py",
            "tools/test_build_truth.py",
        })
        # A climb such as ../fixtures/ from tests/native/ is NOT accepted, though it lands on the
        # tree in place: the mutation corpus compiles a copy of the HLE-thread harness elsewhere
        # (see the next test), and a mention that names tests/fixtures/ works from both.
        offenders = []
        for entry, text in self._tracked_texts(allowed):
            for match in mention.finditer(text):
                if not qualified.search(text[max(0, match.start() - 32):match.start()]):
                    offenders.append(f"{entry}:{text.count(chr(10), 0, match.start()) + 1}")
                    break
        self.assertEqual(offenders, [], "these tracked files still name a fixture folder at the repository root")

    def test_the_hle_thread_harness_includes_resolve_when_the_file_is_copied(self) -> None:
        """The scheduler mutant builds a COPY of tests/native/hle_thread_selftest.c from a scratch folder.

        `tests/fixtures/cosim/mutate.py` copies the harness beside the mutated sched.c and passes it
        as HLE_THREAD_SELFTEST_SOURCE, so a quoted include cannot rely on the harness's own folder:
        one that climbs has to resolve through the include directory every build of it passes
        (src/rt), and none may name a header that exists only beside the harness. An include that
        works only in place builds everywhere except in that mutant, whose verdict then is no-run.
        """
        harness = ROOT / "tests" / "native" / "hle_thread_selftest.c"
        includes = sorted(set(re.findall(
            r'(?m)^\s*#\s*include\s+"([^"]+)"', harness.read_text(encoding="utf-8", errors="replace"))))
        self.assertIn("../../tests/fixtures/mp3_tone/mp3_tone.h", includes)
        for include in includes:
            with self.subTest(include=include):
                if include.startswith("../"):
                    self.assertTrue((ROOT / "src" / "rt" / include).resolve().is_file(),
                                    "a climbing include must resolve from src/rt")
                else:
                    self.assertFalse(
                        (harness.parent / include).is_file() and not (ROOT / "src" / "rt" / include).is_file(),
                        "a header that exists only beside the harness is lost when the harness is copied")

    def test_windows_package_build_uses_builtin_windows_powershell(self) -> None:
        """A consumer build must not need a separately installed PowerShell 7."""
        makefile_text = read_makefile(Path(__file__).resolve().parents[1])
        script_text = (Path(__file__).resolve().parents[1] / "tools" / "copy_build_assets.ps1").read_text(encoding="utf-8")
        self.assertIn("POWERSHELL ?= powershell.exe", makefile_text)
        self.assertIn("$(POWERSHELL) -NoProfile -ExecutionPolicy Bypass -File tools/copy_build_assets.ps1", makefile_text)
        self.assertIn("#requires -Version 5.1", script_text)

    def test_runtime_profile_records_sdl3_identity(self) -> None:
        """runtime_profile.json must record SDL3_PROVIDER, SDL3_VERSION, and SDL3_DIR."""
        if not self.make:
            self.skipTest("GNU Make is required")
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp_build = Path(tmpdir) / "build_test"
            proc = subprocess.run(
                [self.make, "--no-print-directory", f"BUILD_DIR={tmp_build.as_posix()}",
                 f"BUILD_ROOT={Path(tmpdir).as_posix()}", "compiler-info"],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            manifest_file = tmp_build / "runtime_profile.json"
            self.assertTrue(manifest_file.is_file(), "runtime_profile.json must be recorded")
            manifest = json.loads(manifest_file.read_text(encoding="utf-8"))
            entries = manifest.get("sections", {}).get("runtime", {}).get("entries", [])
            self.assertTrue(any(e.startswith("SDL3_PROVIDER=") for e in entries), entries)
            self.assertTrue(any(e.startswith("SDL3_VERSION=") for e in entries), entries)
            self.assertTrue(any(e.startswith("SDL3_DIR=") for e in entries), entries)

    def test_sdl3_competing_provider_isolation_and_precedence(self) -> None:
        """nk_doctor_checks.discover_sdl3_provider isolates MSYS2 UCRT64 from incidental Vulkan SDK SDL3."""
        from unittest import mock
        import nk_doctor_checks
        from nk_doctor_checks import discover_sdl3_provider, Sdl3ProviderError

        # These are the Windows provider rules; every input is a synthetic directory,
        # so pin the platform decision instead of depending on the host running the test.
        with mock.patch.object(nk_doctor_checks.platform, "system", return_value="Windows"),              tempfile.TemporaryDirectory() as tmpdir:
            tmproot = Path(tmpdir)
            msys = tmproot / "msys64" / "ucrt64"
            (msys / "include" / "SDL3").mkdir(parents=True)
            (msys / "include" / "SDL3" / "SDL.h").write_text("#define SDL_MAJOR_VERSION 3\n#define SDL_MINOR_VERSION 4\n#define SDL_MICRO_VERSION 0\n", encoding="utf-8")
            (msys / "lib").mkdir(parents=True)
            (msys / "lib" / "libSDL3.dll.a").write_bytes(b"!<arch>\n")
            (msys / "bin").mkdir(parents=True)
            fake_pe = b"MZ" + b"\x00" * 58 + struct.pack("<I", 64) + b"PE\0\0" + struct.pack("<H", 0x8664)
            (msys / "bin" / "SDL3.dll").write_bytes(fake_pe)

            vulkan = tmproot / "VulkanSDK" / "1.4.363.0"
            (vulkan / "Include" / "SDL3").mkdir(parents=True)
            (vulkan / "Include" / "SDL3" / "SDL.h").write_text("#define SDL_MAJOR_VERSION 3\n", encoding="utf-8")
            (vulkan / "Lib").mkdir(parents=True)
            (vulkan / "Lib" / "SDL3.lib").write_bytes(b"!<arch>\n")
            (vulkan / "Bin").mkdir(parents=True)
            (vulkan / "Bin" / "SDL3.dll").write_bytes(b"MZ")

            prov = discover_sdl3_provider(msys_path=msys, vulkan_sdk=vulkan)
            self.assertEqual(prov.provider, "msys2_ucrt64")
            self.assertEqual(prov.root_dir, msys)
            self.assertEqual(prov.import_lib, msys / "lib" / "libSDL3.dll.a")

            empty_msys = tmproot / "empty_msys"
            (empty_msys / "bin").mkdir(parents=True)
            with self.assertRaises(Sdl3ProviderError) as ctx:
                discover_sdl3_provider(msys_path=empty_msys, vulkan_sdk=vulkan)
            err_msg = str(ctx.exception)
            self.assertIn("SDL3 dependency is missing from the supported MSYS2 UCRT64 toolchain", err_msg)
            self.assertIn("an incidental copy exists in Vulkan SDK", err_msg)
            self.assertIn("pacman -S mingw-w64-ucrt-x86_64-sdl3", err_msg)

            explicit_dir = tmproot / "custom_sdl3"
            (explicit_dir / "include" / "SDL3").mkdir(parents=True)
            (explicit_dir / "include" / "SDL3" / "SDL.h").write_text("#define SDL_MAJOR_VERSION 3\n", encoding="utf-8")
            (explicit_dir / "lib").mkdir(parents=True)
            (explicit_dir / "lib" / "libSDL3.dll.a").write_bytes(b"!<arch>\n")
            prov_exp = discover_sdl3_provider(explicit=str(explicit_dir), msys_path=msys, vulkan_sdk=vulkan)
            self.assertEqual(prov_exp.root_dir, explicit_dir)

            # An explicit tree whose SDL3.dll is not x86-64 (here a 32-bit i386 PE) is refused,
            # as the MSYS2 branch refuses it, not selected as a supported provider.
            (explicit_dir / "bin").mkdir(parents=True)
            i386_pe = b"MZ" + b"\x00" * 58 + struct.pack("<I", 64) + b"PE\0\0" + struct.pack("<H", 0x014C)
            (explicit_dir / "bin" / "SDL3.dll").write_bytes(i386_pe)
            with self.assertRaises(Sdl3ProviderError) as explicit_ctx:
                discover_sdl3_provider(explicit=str(explicit_dir), msys_path=msys, vulkan_sdk=vulkan)
            self.assertIn("not a valid x86-64 PE", str(explicit_ctx.exception))

    def test_sdl3_provider_follows_a_gcc_symlink_into_the_toolchain(self) -> None:
        """A gcc on PATH that links into UCRT64 (ccache's masquerade) selects that toolchain.

        The Windows CI job puts such a link ahead of /ucrt64/bin. Judging the unresolved
        path missed it and fell back to C:\\msys64, which is not the runner's install.
        """
        from unittest import mock
        import nk_doctor_checks
        from nk_doctor_checks import discover_sdl3_provider

        with mock.patch.object(nk_doctor_checks.platform, "system", return_value="Windows"), \
                tempfile.TemporaryDirectory() as tmpdir:
            tmproot = Path(tmpdir).resolve()
            msys = tmproot / "msys64" / "ucrt64"
            (msys / "include" / "SDL3").mkdir(parents=True)
            (msys / "include" / "SDL3" / "SDL.h").write_text("#define SDL_MAJOR_VERSION 3\n", encoding="utf-8")
            (msys / "lib").mkdir(parents=True)
            (msys / "lib" / "libSDL3.dll.a").write_bytes(b"!<arch>\n")
            (msys / "bin").mkdir(parents=True)
            fake_pe = b"MZ" + b"\x00" * 58 + struct.pack("<I", 64) + b"PE\0\0" + struct.pack("<H", 0x8664)
            (msys / "bin" / "SDL3.dll").write_bytes(fake_pe)
            (msys / "bin" / "ccache.exe").write_bytes(b"MZ")
            wrapper = tmproot / "job-cache" / "bin"
            wrapper.mkdir(parents=True)
            gcc_name = "gcc.exe" if os.name == "nt" else "gcc"
            try:
                os.symlink(msys / "bin" / "ccache.exe", wrapper / gcc_name)
            except OSError as error:
                self.skipTest(f"this host cannot create symlinks: {error}")
            if os.name != "nt":
                (msys / "bin" / "ccache.exe").chmod(0o755)
            environment = {key: value for key, value in os.environ.items() if key != "MSYS_PATH"}
            environment["PATH"] = str(wrapper)
            with mock.patch.dict(os.environ, environment, clear=True):
                provider = discover_sdl3_provider(vulkan_sdk=tmproot / "no-vulkan-sdk")
            self.assertEqual(provider.provider, "msys2_ucrt64")
            self.assertEqual(provider.root_dir, msys)


class StrbufSafetyTests(unittest.TestCase):
    """Structural tests ensuring safe cursor-accumulation formatting across source-owned C/C++."""

    def test_strbuf_header_declares_safe_inline_append(self) -> None:
        """src/rt/strbuf.h must define static inline sr_buf_append and sr_buf_append_v with bounds checks."""
        header_path = ROOT / "src" / "rt" / "strbuf.h"
        self.assertTrue(header_path.is_file(), "src/rt/strbuf.h must exist")
        text = header_path.read_text(encoding="utf-8")
        self.assertIn("sr_buf_append", text)
        self.assertIn("sr_buf_append_v", text)
        self.assertIn("n >= cap", text)
        self.assertIn("cap - n - 1", text)
        self.assertIn("format(printf", text)

    def test_trace_paths_use_sr_buf_append_not_unclamped_accumulation(self) -> None:
        """recomp.c, interp.cpp, and ge.c must not use unclamped n += snprintf(buf + n, ...)."""
        recomp_text = (ROOT / "src" / "rt" / "recomp.c").read_text(encoding="utf-8")
        interp_text = (ROOT / "src" / "ref" / "interp.cpp").read_text(encoding="utf-8")
        ge_text = (ROOT / "src" / "rt" / "ge.c").read_text(encoding="utf-8")

        self.assertNotIn("n += snprintf(line + n", recomp_text)
        self.assertIn("sr_buf_append(line, sizeof(line)", recomp_text)

        self.assertNotIn("n += std::snprintf(line + n", interp_text)
        self.assertIn("sr_buf_append(line, sizeof(line)", interp_text)

        self.assertNotIn("bn += snprintf(buf + bn", ge_text)
        self.assertIn("sr_buf_append(buf, sizeof(buf)", ge_text)

    def test_makefile_declares_strbuf_selftest(self) -> None:
        """Makefile must declare strbuf-selftest target in .PHONY and compile strbuf_selftest.c."""
        makefile_text = read_makefile(ROOT)
        self.assertIn("strbuf-selftest", makefile_text)
        self.assertIn("strbuf_selftest.c", makefile_text)


class SharedBuildFileTests(unittest.TestCase):
    """Files two builds share are put in place whole (#5697)."""

    def setUp(self) -> None:
        sys.path.insert(0, str(ROOT / "tools"))
        import build_profile
        self.build_profile = build_profile
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.shared = Path(temporary.name) / "shared" / "font.pgf"

    def test_a_reader_never_finds_a_part_of_the_file(self) -> None:
        self.build_profile.put_in_place(self.shared, b"old")
        replace = os.replace

        def look_then_replace(source, target):
            self.assertEqual(self.shared.read_bytes(), b"old")
            self.assertEqual(Path(source).read_bytes(), b"new font")
            replace(source, target)

        with mock.patch.object(self.build_profile.os, "replace", side_effect=look_then_replace) as moved, \
                mock.patch.object(self.build_profile.os, "fsync", wraps=os.fsync) as flushed:
            self.build_profile.put_in_place(self.shared, b"new font")
        self.assertEqual((flushed.call_count, moved.call_count), (1, 1))
        self.assertEqual(self.shared.read_bytes(), b"new font")
        self.assertEqual(list(self.shared.parent.iterdir()), [self.shared])

    def test_a_file_another_build_reads_is_kept_when_it_is_the_same(self) -> None:
        """Windows refuses the rename then. Make must still see a fresh file, or it runs again."""
        self.build_profile.put_in_place(self.shared, b"font")
        os.utime(self.shared, (1, 1))
        with mock.patch.object(self.build_profile.os, "replace", side_effect=PermissionError):
            self.build_profile.put_in_place(self.shared, b"font")
        self.assertGreater(self.shared.stat().st_mtime, 1)
        self.assertEqual(list(self.shared.parent.iterdir()), [self.shared])

    def test_a_held_file_with_other_bytes_is_tried_again_and_then_refused(self) -> None:
        self.build_profile.put_in_place(self.shared, b"old")
        replace = os.replace
        with mock.patch.object(self.build_profile.time, "sleep"):
            with mock.patch.object(self.build_profile.os, "replace",
                                   side_effect=[PermissionError, mock.DEFAULT], wraps=replace):
                self.build_profile.put_in_place(self.shared, b"new")
            self.assertEqual(self.shared.read_bytes(), b"new")
            with mock.patch.object(self.build_profile.os, "replace", side_effect=PermissionError):
                with self.assertRaises(PermissionError):
                    self.build_profile.put_in_place(self.shared, b"newer")
        self.assertEqual(self.shared.read_bytes(), b"new")
        self.assertEqual(list(self.shared.parent.iterdir()), [self.shared])

    def test_a_held_file_that_cannot_be_read_either_is_tried_again(self) -> None:
        self.build_profile.put_in_place(self.shared, b"font")
        with mock.patch.object(self.build_profile.time, "sleep"), \
                mock.patch.object(self.build_profile.os, "replace",
                                  side_effect=[PermissionError, mock.DEFAULT], wraps=os.replace), \
                mock.patch.object(Path, "read_bytes", side_effect=PermissionError) as read:
            self.build_profile.put_in_place(self.shared, b"font")
        self.assertEqual(read.call_count, 1)
        self.assertEqual(self.shared.read_bytes(), b"font")
        self.assertEqual(list(self.shared.parent.iterdir()), [self.shared])

    def test_the_sdl3_lookup_and_the_font_files_are_put_in_place(self) -> None:
        import nk_doctor_checks as ndc
        with mock.patch.object(ndc, "sdl3_make_fragment", return_value="A := 1\n"), \
                mock.patch.object(ndc, "put_in_place") as put:
            ndc.write_sdl3_make_fragment(str(self.shared))
            ndc.write_build_discovery_make_fragment(str(self.shared), explicit_vulkan="sdk")
        self.assertEqual(put.call_count, 2)
        # Make takes a font as done once its PGF is there: the licence text and the manifest
        # another build copies with it must be there first.
        rules = (ROOT / "mk" / "housekeeping.mk").read_text(encoding="utf-8").splitlines()
        converters = [line for line in rules if "tools/ttf2pgf.py \"$" in line]
        self.assertEqual(len(converters), 3)
        for line in converters:
            self.assertRegex(line, r'--licence-output "\$\(PROJECT_FONT_GENERATED_DIR_PY\)/[^"]*-OFL\.txt"')
        converter = (ROOT / "tools" / "ttf2pgf.py").read_text(encoding="utf-8")
        writer = converter.split("def _write_outputs(", 1)[1].split("\ndef ", 1)[0]
        self.assertLess(writer.index("put_in_place(path, data)"), writer.index("put_in_place(output, image)"))


class Sdl3MakeFragmentTests(unittest.TestCase):
    """The Makefile reads SDL3 and Vulkan variables from one discovery pass."""

    def _fragment(self, provider, pkg_flags=None):
        sys.path.insert(0, str(ROOT / "tools"))
        import nk_doctor_checks as ndc
        from unittest import mock
        flags = pkg_flags or {}
        with mock.patch.object(ndc, "discover_sdl3_provider", return_value=provider),              mock.patch.object(ndc, "_pkg_config_flags", side_effect=lambda f: flags.get(f, "")):
            text = ndc.sdl3_make_fragment()
        return dict(line.split(" := ", 1) for line in text.splitlines())

    def _provider(self, kind, inc, lib):
        sys.path.insert(0, str(ROOT / "tools"))
        import nk_doctor_checks as ndc
        return ndc.Sdl3Provider(provider=kind, root_dir=Path(inc).parent,
                                include_dir=Path(inc), import_lib=Path(lib),
                                runtime_dll=None, version="3.4.0",
                                arch="x86_64", is_supported=True)

    def test_system_default_dirs_are_never_forced_onto_the_search_path(self) -> None:
        values = self._fragment(self._provider("system", "/usr/include",
                                               "/usr/lib/x86_64-linux-gnu/libSDL3.so"))
        self.assertEqual(values["SDL3_INC_FLAGS"], "")
        self.assertEqual(values["SDL3_LDFLAGS"], "")
        self.assertEqual(values["SDL3_ERROR"], "")

    def test_pkg_config_provider_uses_pkg_config_flags(self) -> None:
        values = self._fragment(
            self._provider("pkg_config", "/usr/include", "/usr/lib/libSDL3.so"),
            {"--cflags": "-I/usr/include/SDL3 -D_REENTRANT", "--libs-only-L": ""})
        self.assertEqual(values["SDL3_INC_FLAGS"], "-I/usr/include/SDL3 -D_REENTRANT")
        self.assertNotIn("-I/usr/include ", values["SDL3_INC_FLAGS"] + " ")

    def test_nonstandard_root_is_placed_on_the_search_path(self) -> None:
        values = self._fragment(self._provider("msys2_ucrt64", "C:/msys64/ucrt64/include",
                                               "C:/msys64/ucrt64/lib/libSDL3.dll.a"))
        self.assertEqual(values["SDL3_INC_FLAGS"], '-I"C:/msys64/ucrt64/include"')
        self.assertEqual(values["SDL3_LDFLAGS"], '-L"C:/msys64/ucrt64/lib"')

    def test_a_spaced_toolchain_root_stays_a_single_shell_word(self) -> None:
        """Spaced paths (#368): an unquoted spaced -I/-L splits into phantom compiler arguments."""
        values = self._fragment(self._provider(
            "msys2_ucrt64", "C:/Program Files/SDL3/include",
            "C:/Program Files/SDL3/lib/libSDL3.dll.a"))
        self.assertEqual(values["SDL3_INC_FLAGS"], '-I"C:/Program Files/SDL3/include"')
        self.assertEqual(values["SDL3_LDFLAGS"], '-L"C:/Program Files/SDL3/lib"')
        self.assertEqual(values["SDL3_IMPORT_LIB"], "C:/Program Files/SDL3/lib/libSDL3.dll.a")

    def test_the_import_library_is_the_one_that_was_found(self) -> None:
        """#6168: SDL's own development package for Visual C++ keeps it as lib/x64/SDL3.lib."""
        values = self._fragment(self._provider("explicit", "D:/SDL3/include", "D:/SDL3/lib/x64/SDL3.lib"))
        self.assertEqual(values["SDL3_IMPORT_LIB"], "D:/SDL3/lib/x64/SDL3.lib")
        self.assertEqual(values["SDL3_LDFLAGS"], '-L"D:/SDL3/lib/x64"')

    def test_msys2_provider_with_a_foreign_compiler_fails_closed_without_flags(self) -> None:
        import nk_doctor_checks as ndc
        from unittest import mock
        provider = self._provider("msys2_ucrt64", "C:/msys64/ucrt64/include",
                                  "C:/msys64/ucrt64/lib/libSDL3.dll.a")
        with mock.patch.object(ndc, "discover_sdl3_provider", return_value=provider), \
             mock.patch.object(ndc.shutil, "which", return_value="C:/other/mingw64/bin/gcc.exe"):
            text = ndc.sdl3_make_fragment(compiler="gcc")
        values = dict(line.split(" := ", 1) for line in text.splitlines())
        self.assertEqual(values["SDL3_INC_FLAGS"], "")
        self.assertEqual(values["SDL3_LDFLAGS"], "")
        self.assertIn("sdl3 dependency is missing", values["SDL3_ERROR"].lower())
        self.assertIn("first on PATH", values["SDL3_ERROR"])

    def test_msys2_provider_with_its_own_compiler_emits_flags(self) -> None:
        import nk_doctor_checks as ndc
        from unittest import mock
        provider = self._provider("msys2_ucrt64", "C:/msys64/ucrt64/include",
                                  "C:/msys64/ucrt64/lib/libSDL3.dll.a")
        with mock.patch.object(ndc, "discover_sdl3_provider", return_value=provider), \
             mock.patch.object(ndc.shutil, "which", return_value="C:/msys64/ucrt64/bin/gcc.exe"):
            text = ndc.sdl3_make_fragment(compiler="gcc")
        values = dict(line.split(" := ", 1) for line in text.splitlines())
        self.assertEqual(values["SDL3_ERROR"], "")
        self.assertEqual(values["SDL3_LDFLAGS"], '-L"C:/msys64/ucrt64/lib"')

    def test_combined_fragment_discovers_vulkan_and_sdl3_together(self) -> None:
        import nk_doctor_checks as ndc
        from unittest import mock

        provider = self._provider("system", "/usr/include", "/usr/lib/libSDL3.so")
        sdk = Path("C:/VulkanSDK/1.4.363.0")
        with mock.patch.object(ndc, "discover_vulkan_sdk", return_value=sdk) as discover_vulkan:
            with mock.patch.object(ndc, "discover_sdl3_provider", return_value=provider):
                text = ndc.build_discovery_make_fragment(compiler="gcc")
        values = dict(line.removeprefix("override ").split(" := ", 1) for line in text.splitlines())
        self.assertEqual(values["VULKAN_SDK"], "C:/VulkanSDK/1.4.363.0")
        self.assertEqual(values["SDL3_PROVIDER"], "system")
        self.assertEqual(values["SDL3_VERSION"], "3.4.0")
        discover_vulkan.assert_called_once_with()

    def test_vulkan_discovery_failure_preserves_empty_sdk_and_sdl_output(self) -> None:
        import nk_doctor_checks as ndc
        from unittest import mock

        provider = self._provider("system", "/usr/include", "/usr/lib/libSDL3.so")
        failure = ndc.VulkanSdkError("No usable Vulkan SDK was discovered")
        with mock.patch.object(ndc, "discover_vulkan_sdk", side_effect=failure):
            with mock.patch.object(ndc, "discover_sdl3_provider", return_value=provider):
                expected_sdl = ndc.sdl3_make_fragment(compiler="gcc")
                combined = ndc.build_discovery_make_fragment(compiler="gcc")
        self.assertEqual(combined, "override VULKAN_SDK := \n" + expected_sdl)

    def test_sdl_discovery_failure_preserves_exact_make_error_output(self) -> None:
        import nk_doctor_checks as ndc
        from unittest import mock

        failure = ndc.Sdl3ProviderError("SDL3 dependency is unavailable")
        sdk = Path("C:/VulkanSDK/1.4.363.0")
        with mock.patch.object(ndc, "discover_vulkan_sdk", return_value=sdk):
            with mock.patch.object(ndc, "discover_sdl3_provider", side_effect=failure):
                expected_sdl = ndc.sdl3_make_fragment(compiler="gcc")
                combined = ndc.build_discovery_make_fragment(compiler="gcc")
        self.assertEqual(combined, "override VULKAN_SDK := C:/VulkanSDK/1.4.363.0\n" + expected_sdl)
        values = dict(line.removeprefix("override ").split(" := ", 1) for line in combined.splitlines())
        self.assertEqual(values["SDL3_ERROR"], str(failure))

    def test_explicit_vulkan_override_skips_discovery_and_normalizes_slashes(self) -> None:
        import nk_doctor_checks as ndc
        from unittest import mock

        provider = self._provider("system", "/usr/include", "/usr/lib/libSDL3.so")
        with mock.patch.object(ndc, "discover_vulkan_sdk") as discover_vulkan:
            with mock.patch.object(ndc, "discover_sdl3_provider", return_value=provider):
                text = ndc.build_discovery_make_fragment(
                    compiler="gcc", explicit_vulkan=r"C:\VulkanSDK\1.4.363.0"
                )
        values = dict(line.removeprefix("override ").split(" := ", 1) for line in text.splitlines())
        self.assertEqual(values["VULKAN_SDK"], "C:/VulkanSDK/1.4.363.0")
        discover_vulkan.assert_not_called()

    def test_empty_vulkan_value_preserves_legacy_discovery(self) -> None:
        import nk_doctor_checks as ndc
        from unittest import mock

        provider = self._provider("system", "/usr/include", "/usr/lib/libSDL3.so")
        sdk = Path("C:/VulkanSDK/1.4.363.0")
        with mock.patch.object(ndc, "discover_vulkan_sdk", return_value=sdk) as discover_vulkan:
            with mock.patch.object(ndc, "discover_sdl3_provider", return_value=provider):
                text = ndc.build_discovery_make_fragment(
                    compiler="gcc", explicit_vulkan="", discover_vulkan=True
                )
        values = dict(line.removeprefix("override ").split(" := ", 1) for line in text.splitlines())
        self.assertEqual(values["VULKAN_SDK"], "C:/VulkanSDK/1.4.363.0")
        discover_vulkan.assert_called_once_with()

    def test_empty_make_override_uses_discovered_vulkan_sdk(self) -> None:
        import nk_doctor_checks as ndc
        from unittest import mock

        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            self.skipTest("GNU Make is required")
        provider = self._provider("system", "/usr/include", "/usr/lib/libSDL3.so")
        sdk = Path("C:/VulkanSDK/1.4.363.0")
        with mock.patch.object(ndc, "discover_vulkan_sdk", return_value=sdk):
            with mock.patch.object(ndc, "discover_sdl3_provider", return_value=provider):
                fragment = ndc.build_discovery_make_fragment(compiler="gcc")

        build_root = _make_safe_temp_dir("nk-empty-vulkan-make-")
        self.addCleanup(shutil.rmtree, build_root, True)
        fragment_path = build_root / "discovery.mk"
        makefile_path = build_root / "Makefile"
        fragment_path.write_text(fragment, encoding="utf-8")
        makefile_path.write_text(
            f"include {fragment_path.as_posix()}\n"
            ".PHONY: probe\n"
            "probe:\n"
            "\t@echo VULKAN_SDK=$(VULKAN_SDK)\n",
            encoding="utf-8",
        )
        result = subprocess.run(
            [make, "--no-print-directory", "-f", str(makefile_path), "probe", "VULKAN_SDK="],
            cwd=build_root, capture_output=True, text=True, encoding="utf-8", errors="replace", check=False,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("VULKAN_SDK=C:/VulkanSDK/1.4.363.0", result.stdout)

    def test_make_discovery_import_skips_doctor_only_dependencies(self) -> None:
        code = (
            "import sys; sys.path.insert(0, 'tools'); import nk_doctor_checks; "
            "assert 'nk_core' not in sys.modules; "
            "assert 'nk_core.prereq_fetcher' not in sys.modules; "
            "assert 'shader_embed' not in sys.modules"
        )
        result = subprocess.run(
            [sys.executable, "-c", code], cwd=ROOT, capture_output=True, text=True,
            encoding="utf-8", errors="replace", check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_makefile_discovers_sdl3_and_vulkan_once_per_parse(self) -> None:
        makefile_text = read_makefile(ROOT)
        normal_discovery = makefile_text.split(
            "# SDL3 and Vulkan dependency discovery.", 1
        )[1].split("\nelse\nSDL3_PROVIDER", 1)[0]
        empty_sdk_branch = normal_discovery.split("ifeq ($(VULKAN_SDK),)", 1)[1].split("\nelse\n", 1)[0]
        explicit_sdk_branch = normal_discovery.split("\nelse\n", 1)[1].rsplit("\nendif", 1)[0]
        self.assertEqual(empty_sdk_branch.count("$(shell"), 1)
        self.assertIn("write_build_discovery_make_fragment", empty_sdk_branch)
        self.assertNotIn("write_sdl3_make_fragment", empty_sdk_branch)
        self.assertEqual(explicit_sdk_branch.count("$(shell"), 1)
        self.assertIn("write_sdl3_make_fragment", explicit_sdk_branch)
        self.assertNotIn("write_build_discovery_make_fragment", explicit_sdk_branch)
        self.assertIn(r"VULKAN_SDK := $(subst \,/,$(VULKAN_SDK))", normal_discovery)
        self.assertIn("$(error SDL3 discovery failed:", normal_discovery)
        self.assertNotIn("origin VULKAN_SDK", normal_discovery)
        self.assertNotIn("from vulkan_sdk import", normal_discovery)
        self.assertNotIn("query_sdl3_info", makefile_text)



class ProfileEntriesEnvTransportTests(unittest.TestCase):
    """Runtime profile entries with quotes/spaces travel through the environment (#368).

    A flag list such as CFLAGS now carries quoted -I/-L paths; handing that text
    to `build_profile hash --entry` on a command line would let cmd.exe/sh split
    it into phantom arguments before Python ever sees it. The environment is the
    transport that survives, matching GAME_EXTRA_ELFS_ENV, and the digest must
    not depend on which transport was used.
    """

    ENV_VAR = "NK_TEST_PROFILE_ENTRIES"

    def _run(self, args: list[str], env) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, str(PROFILE_TOOL), *args],
            capture_output=True, text=True, encoding="utf-8",
            errors="replace", check=False, env=env,
        )

    @staticmethod
    def _compiler() -> str:
        return shutil.which("python") or shutil.which("python3") or sys.executable

    def test_entries_env_hash_matches_identical_argv_entries(self) -> None:
        entries = [
            'CFLAGS=-O0 -I"C:/a b/include" -DSR_BUILD_DIR=\\"build/x\\"',
            "SDL3_DIR=C:/a b/sdl3",
        ]
        argv_args = ["hash", "--compiler", self._compiler()]
        for entry in entries:
            argv_args += ["--entry", entry]
        argv_run = self._run(argv_args, dict(os.environ))
        env = dict(os.environ, **{self.ENV_VAR: "\n".join(entries)})
        env_run = self._run(
            ["hash", "--compiler", self._compiler(),
             "--entries-env", self.ENV_VAR],
            env,
        )
        self.assertEqual(argv_run.returncode, 0, argv_run.stderr)
        self.assertEqual(env_run.returncode, 0, env_run.stderr)
        self.assertEqual(argv_run.stdout.strip(), env_run.stdout.strip())

    def test_entries_env_and_argv_entries_conflict_fails_closed(self) -> None:
        env = dict(os.environ, **{self.ENV_VAR: "A=1"})
        proc = self._run(
            ["hash", "--compiler", self._compiler(),
             "--entry", "A=1", "--entries-env", self.ENV_VAR],
            env,
        )
        self.assertEqual(proc.returncode, 2, proc.stderr)
        self.assertIn("conflicting sources", proc.stderr)

    def test_entries_file_hash_matches_identical_env_entries(self) -> None:
        entries = [
            'CFLAGS=-O0 -I"C:/a b/include" -DSR_BUILD_DIR=\\"build/x\\"',
            "EXTRA_ELF_ARGS=--extra-elf=a.prx@runtime --extra-elf=b.prx@0x08900000",
        ]
        env = dict(os.environ, **{self.ENV_VAR: "\n".join(entries)})
        env_run = self._run(
            ["hash", "--compiler", self._compiler(), "--entries-env", self.ENV_VAR], env)
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "entries"
            # Make's $(file ...) writes the value and a trailing newline.
            path.write_text("\n".join(entries) + "\n", encoding="utf-8", newline="\n")
            file_run = self._run(
                ["hash", "--compiler", self._compiler(), "--entries-file", str(path)],
                dict(os.environ))
            conflict = self._run(
                ["hash", "--compiler", self._compiler(), "--entries-file", str(path),
                 "--entry", "A=1"],
                dict(os.environ))
        self.assertEqual(env_run.returncode, 0, env_run.stderr)
        self.assertEqual(file_run.returncode, 0, file_run.stderr)
        self.assertEqual(env_run.stdout.strip(), file_run.stdout.strip())
        self.assertEqual(conflict.returncode, 2, conflict.stderr)
        self.assertIn("conflicting sources", conflict.stderr)
        missing = self._run(
            ["hash", "--compiler", self._compiler(), "--entries-file",
             str(Path(tempfile.gettempdir()) / "nakagawa-no-such-entries-file")],
            dict(os.environ))
        self.assertEqual(missing.returncode, 2, missing.stderr)
        self.assertIn("could not be read", missing.stderr)

    def test_hash_profiles_matches_individual_hashes_and_reuses_common_inputs(self) -> None:
        import build_profile
        from unittest import mock

        compiler = "nk-build-profile-test-compiler-not-found"
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            codegen_file = directory / "codegen-entries"
            runtime_file = directory / "runtime-entries"
            header = directory / "recomp.h"
            codegen_entries = ["GAME_NAME=fixture", 'CFLAGS=-I"C:/fixture path"']
            runtime_entries = ["CFLAGS=-O0", "SDL3_PROVIDER=msys2_ucrt64"]
            recomp_entries = ["RECOMP_FLAGS=  -O2  ", "TRACE=0", "PERF_AOT_INSTRUCTIONS=0"]
            codegen_file.write_text("\n".join(codegen_entries) + "\n", encoding="utf-8")
            runtime_file.write_text("\n".join(runtime_entries) + "\n", encoding="utf-8")
            header.write_text("#define ABI 1\n", encoding="ascii")

            profiles = [
                (compiler, codegen_entries),
                (compiler, runtime_entries),
                (compiler, recomp_entries),
            ]
            expected = [
                build_profile.profile_hash(
                    build_profile.profile_payload(item_compiler, entries, [str(header)])
                )
                for item_compiler, entries in profiles
            ]
            with mock.patch.object(
                build_profile, "compiler_identity", wraps=build_profile.compiler_identity
            ) as compiler_identity, mock.patch.object(
                build_profile, "file_content_identity", wraps=build_profile.file_content_identity
            ) as file_identity:
                actual = build_profile.profile_hashes(profiles, [str(header)])
            self.assertEqual(actual, expected)
            self.assertEqual(compiler_identity.call_count, 1)
            self.assertEqual(file_identity.call_count, 1)

            proc = self._run(
                [
                    "hash-profiles",
                    "--codegen-compiler", compiler,
                    "--codegen-entries-file", str(codegen_file),
                    "--runtime-compiler", compiler,
                    "--runtime-entries-file", str(runtime_file),
                    "--recomp-compiler", compiler,
                    *[item for entry in recomp_entries for item in ("--recomp-entry", entry)],
                    "--file", str(header),
                ],
                dict(os.environ),
            )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.splitlines(), expected)

    def test_make_batches_profile_hashes_for_normal_build_parses(self) -> None:
        makefile = read_makefile(ROOT)
        self.assertEqual(makefile.count(" hash-profiles "), 1)
        self.assertIn("_PROFILE_HASHES := $(shell", makefile)
        self.assertIn("CODEGEN_PROFILE_HASH := $(word 1,$(_PROFILE_HASHES))", makefile)
        self.assertIn("RUNTIME_PROFILE_HASH := $(word 2,$(_PROFILE_HASHES))", makefile)
        self.assertIn("RECOMP_PROFILE_HASH := $(word 3,$(_PROFILE_HASHES))", makefile)

    def test_unset_entries_env_fails_closed(self) -> None:
        env = dict(os.environ)
        env.pop(self.ENV_VAR, None)
        proc = self._run(
            ["hash", "--compiler", self._compiler(),
             "--entries-env", self.ENV_VAR],
            env,
        )
        self.assertEqual(proc.returncode, 2, proc.stderr)
        self.assertIn(self.ENV_VAR, proc.stderr)


_IMPORT_ERRORS = frozenset({"ImportError", "ModuleNotFoundError"})


def _catches_import_error(handler: ast.ExceptHandler) -> bool:
    kinds = handler.type.elts if isinstance(handler.type, ast.Tuple) else [handler.type]
    return any((isinstance(kind, ast.Name) and kind.id in _IMPORT_ERRORS)
               or (isinstance(kind, ast.Attribute) and kind.attr in _IMPORT_ERRORS)
               for kind in kinds if kind is not None)


def _unguarded_sibling_imports(source: str, sibling_modules: set[str]) -> list[str]:
    """`name (line N)` for each sibling import that no working path idiom covers.

    A sibling import is covered when it sits in a `try` that catches ImportError or
    ModuleNotFoundError (the `from tools import x` fallback), or when a module-level
    `sys.path.insert`/`sys.path.append` call runs first: before it in the file for an
    import executed at import time, anywhere at module level for one inside a function,
    or earlier in the same function. Only code counts: the same words in a string or
    comment cover nothing.
    """
    tree = ast.parse(source)
    parents = {child: parent for parent in ast.walk(tree) for child in ast.iter_child_nodes(parent)}

    def enclosing(node: ast.AST) -> list[ast.AST]:
        chain = []
        while node in parents:
            node = parents[node]
            chain.append(node)
        return chain

    def is_path_call(node: ast.AST) -> bool:
        return (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                and node.func.attr in ("insert", "append")
                and isinstance(node.func.value, ast.Attribute) and node.func.value.attr == "path"
                and isinstance(node.func.value.value, ast.Name) and node.func.value.value.id == "sys")

    functions = (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)

    def innermost_function(node: ast.AST) -> ast.AST | None:
        return next((parent for parent in enclosing(node) if isinstance(parent, functions)), None)

    path_calls = [(innermost_function(node), cast(ast.Call, node).lineno)
                  for node in ast.walk(tree) if is_path_call(node)]
    path_lines = [line for function, line in path_calls if function is None]
    unguarded: list[str] = []
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            names = [alias.name for alias in node.names if alias.name in sibling_modules]
        elif isinstance(node, ast.ImportFrom) and node.level == 0 and node.module in sibling_modules:
            names = [cast(str, node.module)]
        else:
            continue
        if not names:
            continue
        chain = enclosing(node)
        if any(isinstance(parent, ast.Try) and any(_catches_import_error(h) for h in parent.handlers)
               for parent in chain):
            continue
        function = innermost_function(node)
        if any(function is not None or line < node.lineno for line in path_lines):
            continue
        if function is not None and any(owner is function and line < node.lineno
                                        for owner, line in path_calls):
            continue  # the function puts tools on the path itself before it imports
        unguarded.extend(f"{name} (line {node.lineno})" for name in names)
    return unguarded


class ToolsModuleImportPathTests(unittest.TestCase):
    """Regression tests ensuring test modules under tools/ use path idioms for sibling imports."""

    def test_tools_test_modules_importing_siblings_use_path_idiom(self) -> None:
        """Every tools/test_*.py importing a tools sibling must insert tools into sys.path."""
        tools_dir = ROOT / "tools"
        sibling_modules = {p.stem for p in tools_dir.glob("*.py") if not p.name.startswith("test_")}

        missing: list[tuple[str, list[str]]] = []
        for path in sorted(tools_dir.glob("test_*.py")):
            imported = _unguarded_sibling_imports(path.read_text(encoding="utf-8"), sibling_modules)
            if imported:
                missing.append((path.name, imported))

        self.assertEqual(
            missing,
            [],
            f"Test modules under tools/ import siblings without sys.path idiom: {missing}",
        )

    def test_the_idiom_must_be_code_that_covers_the_import(self) -> None:
        """Failing-before proof: the idiom's words in a string, a comment or an unrelated
        try, or a path call after the import, cover nothing."""
        siblings = {"flight_diff", "scratch_dir"}
        uncovered = {
            "string": 'SCRIPT = "import sys; sys.path.insert(0, x)"\nimport flight_diff\n',
            "comment": "# sys.path.append(TOOLS) is not needed\nimport flight_diff\n",
            "unrelated try": ("try:\n    import json\nexcept ImportError:\n    json = None\n"
                              "from flight_diff import main\n"),
            "path call after": "import sys\nimport flight_diff\nsys.path.insert(0, 'tools')\n",
            "path call in a function": ("import sys\nimport flight_diff\n"
                                        "def setUpModule():\n    sys.path.insert(0, 'tools')\n"),
        }
        for label, source in uncovered.items():
            with self.subTest(label):
                self.assertEqual(len(_unguarded_sibling_imports(source, siblings)), 1, source)
        covered = {
            "try fallback": ("try:\n    import scratch_dir\nexcept ModuleNotFoundError:\n"
                             "    from tools import scratch_dir\n"),
            "path call first": "import sys\nsys.path.insert(0, 'tools')\nimport flight_diff\n",
            "deferred import": ("import sys\ndef load():\n    import flight_diff\n"
                                "sys.path.append('tools')\n"),
            "package import": "from tools import flight_diff\nimport tools.scratch_dir\n",
            "same function": ("import sys\ndef setUp(self):\n    sys.path.insert(0, TOOLS)\n"
                              "    import flight_diff\n"),
        }
        for label, source in covered.items():
            with self.subTest(label):
                self.assertEqual(_unguarded_sibling_imports(source, siblings), [], source)


#: Module-level functions that delete the path passed as their first argument.
_DELETING_FUNCTIONS = frozenset({
    ("shutil", "rmtree"), ("os", "remove"), ("os", "unlink"), ("os", "rmdir"), ("os", "removedirs"),
})
#: Path methods that delete the path they are called on.
_DELETING_METHODS = frozenset({"unlink", "rmdir"})
_MAKE_PROGRAMS = frozenset({"make", "mingw32-make", "gmake"})
#: A variable named for a make program (`make`, `make_name`, `self.make`).
_MAKE_PROGRAM_NAME = re.compile(r"(?:^|_)g?make(?:_|$)")
_SCRATCH_ROOT_VARIABLES = ("BUILD_ROOT", "LOG_DIR")
#: Calls that launch the process whose argv list is their first argument.
_PROCESS_LAUNCHERS = frozenset({"run", "Popen", "check_output", "check_call", "call"})
#: Make options that run another directory's Makefile, so the run builds in that tree.
_OTHER_TREE_MAKE_OPTIONS = frozenset({"-C", "--directory"})
#: A Make variable bound to a checkout build/ path literal, such as PLAYER_EXE=build/x.exe.
_BUILD_PATH_BINDING = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*=(?:\./)?build[/\\]")
#: A Makefile line naming the checkout's build/ tree literally (not derived from BUILD_ROOT).
_LITERAL_BUILD_PATH = re.compile(r"(?<![\w$./\\-])build[/\\]|Path\(\s*['\"]build['\"]\s*\)")


def _suite_test_files() -> list[Path]:
    """Every Python test module the suite discovers under tools/ and tests/."""
    return sorted((ROOT / "tools").glob("test_*.py")) + sorted((ROOT / "tests").rglob("test_*.py"))


def _instance_attribute(node: ast.AST) -> str | None:
    """`self.x` / `cls.x` as `@x`, so instance state is tracked apart from locals."""
    if (isinstance(node, ast.Attribute) and isinstance(node.value, ast.Name)
            and node.value.id in ("self", "cls")):
        return "@" + node.attr
    return None


#: Path methods and properties whose result is still a path at or under the receiver.
_PATH_DERIVING_ATTRIBUTES = frozenset({
    "absolute", "expanduser", "glob", "iterdir", "joinpath", "parent", "parents",
    "resolve", "rglob", "walk", "with_name", "with_stem", "with_suffix",
})
#: Callables that turn a path argument into a path (or its string spelling).
_PATH_CONSTRUCTORS = frozenset({
    "Path", "PurePath", "PosixPath", "WindowsPath", "str", "fspath",
    "join", "abspath", "realpath", "normpath", "dirname",
})


def _is_anchored(node: ast.AST, anchored: set[str]) -> bool:
    """True when ``node`` evaluates to a path derived from an anchored name.

    Only path-preserving operations carry the anchor (`/`, `.parent`, `.resolve()`,
    `.glob()`, `Path(...)`, `os.path.join(...)`, f-strings, containers), so data
    read from a checkout file (`json.loads((ROOT / "x.json").read_text())`) does
    not make everything computed from it look like a checkout path.
    """
    attribute = _instance_attribute(node)
    if attribute is not None:
        return attribute in anchored
    if isinstance(node, ast.Name):
        return node.id in anchored
    if isinstance(node, ast.Attribute):
        return node.attr in _PATH_DERIVING_ATTRIBUTES and _is_anchored(node.value, anchored)
    if isinstance(node, ast.Subscript):
        return _is_anchored(node.value, anchored)
    if isinstance(node, ast.BinOp) and isinstance(node.op, (ast.Div, ast.Add)):
        return _is_anchored(node.left, anchored)
    if isinstance(node, ast.Call):
        func = node.func
        if isinstance(func, ast.Attribute) and func.attr in _PATH_DERIVING_ATTRIBUTES:
            return _is_anchored(func.value, anchored)
        name = func.id if isinstance(func, ast.Name) else (
            func.attr if isinstance(func, ast.Attribute) else None)
        return name in _PATH_CONSTRUCTORS and any(
            _is_anchored(argument, anchored) for argument in node.args)
    if isinstance(node, ast.IfExp):
        return _is_anchored(node.body, anchored) or _is_anchored(node.orelse, anchored)
    if isinstance(node, (ast.List, ast.Tuple, ast.Set)):
        return any(_is_anchored(element, anchored) for element in node.elts)
    if isinstance(node, (ast.Starred, ast.FormattedValue, ast.NamedExpr)):
        return _is_anchored(node.value, anchored)
    if isinstance(node, ast.JoinedStr):
        return any(_is_anchored(value, anchored) for value in node.values)
    return False


def _bound_names(target: ast.AST) -> list[str]:
    """Names a binding target rebinds; item or attribute stores rebind nothing."""
    attribute = _instance_attribute(target)
    if attribute is not None:
        return [attribute]
    if isinstance(target, ast.Name):
        return [target.id]
    if isinstance(target, ast.Starred):
        return _bound_names(target.value)
    if isinstance(target, (ast.Tuple, ast.List)):
        return [name for element in target.elts for name in _bound_names(element)]
    return []


#: The bindings of one AST node, kept for the length of one scan (#4167). The checkout scan
#: asks for the same scope's bindings several times (each class's fixed point, then each
#: function, then the scan itself); a tree is never changed while it is scanned.
_Bindings = dict[ast.AST, list[tuple[list[str], ast.AST]]]


def _assignments(scope: ast.AST, memo: _Bindings | None = None) -> list[tuple[list[str], ast.AST]]:
    """(bound names, value) for every assignment and for-loop binding in ``scope``.

    ``memo``, when given, holds the result for each scope already read in the same tree.
    """
    if memo is not None:
        known = memo.get(scope)
        if known is None:
            known = memo[scope] = _assignments(scope)
        return known
    bindings: list[tuple[list[str], ast.AST]] = []
    for node in ast.walk(scope):
        if isinstance(node, ast.Assign):
            targets, value = node.targets, node.value
        elif isinstance(node, (ast.AnnAssign, ast.AugAssign)) and node.value is not None:
            targets, value = [node.target], node.value
        elif isinstance(node, (ast.For, ast.AsyncFor, ast.comprehension)):
            targets, value = [node.target], node.iter
        elif isinstance(node, ast.withitem) and node.optional_vars is not None:
            targets, value = [node.optional_vars], node.context_expr
        else:
            continue
        names = [name for target in targets for name in _bound_names(target)]
        if names:
            bindings.append((names, value))
    return bindings


def _propagate(bindings: list[tuple[list[str], ast.AST]], anchored: set[str]) -> set[str]:
    """Close ``anchored`` over ``bindings``: a name bound from an anchored value is anchored."""
    anchored = set(anchored)
    changed = True
    while changed:
        changed = False
        for names, value in bindings:
            if not set(names) <= anchored and _is_anchored(value, anchored):
                anchored.update(names)
                changed = True
    return anchored


#: Wrappers that hand back the program they are given: `cast(str, self.make)` (the
#: suite's own idiom), `os.fspath(make)`, `str(make)`, `Path(make)`.
_PROGRAM_PASSTHROUGH_CALLS = frozenset({"cast", "str", "fspath", "Path", "PurePath"})


def _is_make_program(node: ast.AST) -> bool:
    if isinstance(node, ast.Call) and node.args and _call_name(node) in _PROGRAM_PASSTHROUGH_CALLS:
        # cast(T, value) carries the program in its last argument, the others in the first.
        return _is_make_program(node.args[-1] if _call_name(node) == "cast" else node.args[0])
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return Path(node.value).stem.lower() in _MAKE_PROGRAMS
    if isinstance(node, ast.Name):
        return _MAKE_PROGRAM_NAME.search(node.id.lower()) is not None
    return isinstance(node, ast.Attribute) and _MAKE_PROGRAM_NAME.search(node.attr.lower()) is not None


def _make_directory_operands(elements: list[ast.expr]) -> list[ast.expr | None]:
    """The operand of each `-C DIR`, `-CDIR`, `--directory DIR` or `--directory=DIR` in an argv.

    An operand that cannot be read from the argv (the option is the last element) is None.
    """
    operands: list[ast.expr | None] = []
    for index, element in enumerate(elements):
        if _literal_text(element) in _OTHER_TREE_MAKE_OPTIONS:
            operands.append(elements[index + 1] if index + 1 < len(elements) else None)
            continue
        prefix = _literal_prefix(element)
        for option in ("--directory=", "-C"):
            if not prefix.startswith(option):
                continue
            if isinstance(element, ast.Constant):
                operands.append(ast.Constant(cast(str, element.value)[len(option):]))
            else:
                rest = cast(ast.JoinedStr, element).values[1:]
                head = prefix[len(option):]
                if head:
                    rest = [ast.Constant(head), *rest]
                operands.append(rest[0].value if len(rest) == 1 and isinstance(
                    rest[0], ast.FormattedValue) else ast.JoinedStr(rest))
            break
    return operands


#: Calls that keep the directory they are given (they only respell it).
_SAME_DIRECTORY_CALLS = frozenset({"str", "fspath", "Path", "PurePath", "abspath", "realpath", "normpath"})
_SAME_DIRECTORY_METHODS = frozenset({"resolve", "absolute", "expanduser"})


def _same_directory_operand(node: ast.AST) -> ast.AST:
    """``node`` with the wrappers that keep the same directory removed."""
    while True:
        if isinstance(node, ast.Call):
            if isinstance(node.func, ast.Attribute) and node.func.attr in _SAME_DIRECTORY_METHODS:
                node = node.func.value
                continue
            if node.args and _call_name(node) in _SAME_DIRECTORY_CALLS:
                node = node.args[0]
                continue
        if isinstance(node, ast.JoinedStr) and len(node.values) == 1:
            node = node.values[0]
            continue
        if isinstance(node, ast.FormattedValue):
            node = node.value
            continue
        return node


def _descends_below_anchor(node: ast.AST, anchored: set[str]) -> bool:
    """True for a path beneath a checkout-anchored one: `ROOT / "tests"`, `ROOT.joinpath("x")`."""
    node = _same_directory_operand(node)
    if isinstance(node, ast.BinOp) and isinstance(node.op, (ast.Div, ast.Add)):
        return _is_anchored(node.left, anchored)
    return (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
            and node.func.attr == "joinpath" and bool(node.args)
            and _is_anchored(node.func.value, anchored))


def _subtree_names(bindings: list[tuple[list[str], ast.AST]], anchored: set[str]) -> set[str]:
    """Anchored names every binding of which is a path beneath the anchor, not the anchor."""
    descending: dict[str, bool] = {}
    for names, value in bindings:
        for name in names:
            descending[name] = descending.get(name, True) and _descends_below_anchor(value, anchored)
    return {name for name, below in descending.items() if below}


def _names_checkout_root(node: ast.AST, anchored: set[str], subtrees: set[str]) -> bool:
    """True when ``node`` is a checkout-anchored directory itself, not a path beneath it.

    `-C str(ROOT)` runs the repository Makefile; `-C str(ROOT / "tests" / "fixtures")`,
    or a name bound only to such a path, runs a fixture tree's own Makefile and is a
    different tree. Only wrappers that keep the same directory (`str`, `os.fspath`,
    `Path`, `.resolve()`, an f-string of the value alone) are seen through.
    """
    node = _same_directory_operand(node)
    attribute = _instance_attribute(node)
    if attribute is not None:
        return attribute in anchored and attribute not in subtrees
    if isinstance(node, ast.Name):
        return node.id in anchored and node.id not in subtrees
    return False


def _literal_prefix(node: ast.AST) -> str:
    """The constant text an argv element starts with (an f-string's leading literal)."""
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return node.value
    if isinstance(node, ast.JoinedStr) and node.values:
        first = node.values[0]
        if isinstance(first, ast.Constant) and isinstance(first.value, str):
            return first.value
    return ""


def _literal_text(node: ast.AST) -> str | None:
    """The text of a constant argv element, or None when it is not a constant string."""
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return node.value
    return None


def _is_goal_like(node: ast.AST) -> bool:
    """True for an argv element that may name a Make goal rather than an option or NAME=value."""
    if isinstance(node, ast.Starred):
        return True
    text = _literal_text(node)
    if text is not None:
        return bool(text) and not text.startswith("-") and "=" not in text
    prefix = _literal_prefix(node)
    return "=" not in prefix and not prefix.startswith("-")


def _call_name(call: ast.Call) -> str | None:
    if isinstance(call.func, ast.Name):
        return call.func.id
    if isinstance(call.func, ast.Attribute):
        return call.func.attr
    return None


def _argv_extensions(scope: ast.AST, name: str) -> list[ast.expr]:
    """Elements added to the argv list ``name`` by `name += [...]`, `.append(x)` or `.extend(xs)`."""
    added: list[ast.expr] = []
    for node in ast.walk(scope):
        if isinstance(node, ast.AugAssign) and isinstance(node.target, ast.Name) \
                and node.target.id == name:
            added.extend(node.value.elts if isinstance(node.value, ast.List) else [node.value])
        elif (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
              and node.func.attr in ("append", "extend") and isinstance(node.func.value, ast.Name)
              and node.func.value.id == name):
            for argument in node.args:
                if node.func.attr == "extend" and isinstance(argument, ast.List):
                    added.extend(argument.elts)
                else:
                    added.append(argument)
    return added


def _checkout_scopes(tree: ast.Module, memo: _Bindings | None = None
                     ) -> list[tuple[ast.AST, set[str]]]:
    """Each function and module-level statement, with the names anchored to the checkout there.

    A path is *checkout-anchored* when it is computed from `__file__` (the usual
    `ROOT = Path(__file__).resolve().parents[1]`), from a module-level name derived
    from it (`ROOT`, `TOOLS`, `ROOT / "build"` ...), or from a local or `self`/`cls`
    attribute bound to such a value.
    """
    if memo is None:
        memo = {}
    module_level = [node for node in tree.body if not isinstance(
        node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef))]
    module_bindings: list[tuple[list[str], ast.AST]] = []
    for node in module_level:
        module_bindings.extend(_assignments(node, memo))
    anchored_module = _propagate(module_bindings, {"__file__"})

    # Attributes a class binds from anchored values in any of its methods. Each
    # method's locals stay its own; only `self.x` / `cls.x` flow between methods.
    class_attrs: dict[ast.ClassDef, set[str]] = {}
    for cls in (n for n in ast.walk(tree) if isinstance(n, ast.ClassDef)):
        methods = [n for n in cls.body if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef))]
        attrs: set[str] = set()
        while True:
            found = set(attrs)
            for method in methods:
                found |= {name for name in _propagate(_assignments(method, memo), anchored_module | attrs)
                          if name.startswith("@")}
            if found == attrs:
                break
            attrs = found
        class_attrs[cls] = attrs

    owner: dict[ast.AST, ast.ClassDef] = {}
    for cls in class_attrs:
        for child in ast.walk(cls):
            owner.setdefault(child, cls)

    functions = [n for n in ast.walk(tree) if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef))]
    nested = {child for fn in functions for child in ast.walk(fn) if child is not fn
              and isinstance(child, (ast.FunctionDef, ast.AsyncFunctionDef))}
    scopes: list[tuple[ast.AST, set[str]]] = []
    for fn in functions:
        if fn in nested:
            continue  # scanned with its enclosing function, whose bindings it closes over
        anchored = set(anchored_module)
        owner_class = owner.get(fn)
        if owner_class is not None:
            anchored |= class_attrs[owner_class]
        scopes.append((fn, _propagate(_assignments(fn, memo), anchored)))
    scopes.extend((node, anchored_module) for node in module_level)
    return scopes


def _scan_for_checkout_damage(source: str, label: str) -> list[str]:
    """Report deletions and Make runs that could damage the real checkout's build/ or logs/.

    * `shutil.rmtree`, `os.remove`/`unlink`/`rmdir`, `Path.unlink`/`rmdir` (called
      directly or registered with `addCleanup`) on a checkout-anchored path;
    * a destructive Make goal (clean, clean-fixtures, distclean, tidy, clean-all)
      without scratch `BUILD_ROOT=` and `LOG_DIR=` overrides that are not
      checkout-anchored;
    * any other Make run -- a list starting with make that is passed straight to a
      process launcher or assigned to a name -- for a goal other than `help` without
      a scratch `BUILD_ROOT=`. Parsing a Makefile writes beneath BUILD_ROOT even for
      a dry run: the SDL3 discovery fragment, and a named title's profile stamps and
      the objects they invalidate;
    * a Make run that binds a variable to a checkout build/ path literal, such as
      `PLAYER_EXE=build/x.exe`.

    A run is not checked when it names another tree with `-C`, or when its `cwd=`
    is given and is not checkout-anchored (it then builds in that tree); a `-C` that
    names the checkout itself (`-C str(ROOT)`) is checked like a run there. The make
    program may be wrapped (`cast(str, self.make)`, `os.fspath(make)`). Lists that
    are assertion arguments, dictionary values or arguments to other helpers are
    not runs and are not followed. A goal held in a variable is invisible to the
    scan; `_run_scratch_make` refuses checkout roots at run time.
    """
    tree = ast.parse(source, label)
    parents = {child: parent for parent in ast.walk(tree)
               for child in ast.iter_child_nodes(parent)}
    findings: list[tuple[int, str]] = []

    def report(node: ast.AST, message: str) -> None:
        findings.append((cast(ast.expr, node).lineno, message))

    def check_make_run(node: ast.List, scope: ast.AST, is_anchored, anchored: set[str],
                       subtrees: set[str]) -> None:
        elements = list(node.elts)
        if not elements or not _is_make_program(elements[0]):
            return
        parent = parents.get(node)
        foreign_tree = False
        if isinstance(parent, (ast.Assign, ast.AnnAssign, ast.AugAssign)) and parent.value is node:
            # A run assembled in a variable: its later `name += [...]`, `name.append(x)`
            # and `name.extend(xs)` elements belong to the same argv.
            targets = parent.targets if isinstance(parent, ast.Assign) else [parent.target]
            for target in targets:
                if isinstance(target, ast.Name):
                    elements.extend(_argv_extensions(scope, target.id))
        elif (isinstance(parent, ast.Call) and parent.args[:1] == [node]
              and _call_name(parent) in _PROCESS_LAUNCHERS):
            cwd = next((kw.value for kw in parent.keywords if kw.arg == "cwd"), None)
            foreign_tree = cwd is not None and not is_anchored(cwd)
        else:
            return  # data, an assertion's expected argv, or an argument to another helper

        for element in elements:
            argument = _literal_prefix(element)
            if _BUILD_PATH_BINDING.match(argument):
                report(node, f"passes {argument.partition('=')[0]}= a checkout build/ path "
                             f"({argument}); the run writes its output into the real build/ tree")

        destructive = sorted({
            literal for e in elements
            if (literal := _literal_text(e)) is not None and literal in DESTRUCTIVE_MAKE_GOALS
        })
        if destructive:
            for variable in _SCRATCH_ROOT_VARIABLES:
                overrides = [e for e in elements if _literal_prefix(e).startswith(variable + "=")]
                if not overrides:
                    report(node, f"runs destructive Make goal(s) {destructive} without a scratch "
                                 f"{variable}=; use _run_scratch_make")
                elif any(is_anchored(e) for e in overrides):
                    report(node, f"runs destructive Make goal(s) {destructive} with {variable} "
                                 f"inside the repository checkout")
            return
        directories = _make_directory_operands(elements)
        names_checkout = any(operand is not None and _names_checkout_root(operand, anchored, subtrees)
                             for operand in directories)
        if not names_checkout and (foreign_tree or directories):
            return  # it builds in the tree -C or cwd= names, which is not the checkout
        goal_like = [e for e in elements[1:] if _is_goal_like(e)]
        if not goal_like or all(_literal_text(e) == "help" for e in goal_like):
            return
        goals = [
            literal for e in goal_like if (literal := _literal_text(e))
        ] or ["the default goal"]
        relocations = [e for e in elements if _literal_prefix(e).startswith("BUILD_ROOT=")]
        if not relocations:
            report(node, f"runs Make for {goals} without a scratch BUILD_ROOT=; parsing writes the "
                         "checkout's build/ (the SDL3 discovery fragment, and a named title's "
                         "profile stamps and objects)")
        elif all(is_anchored(e) for e in relocations):
            report(node, f"runs Make for {goals} with BUILD_ROOT inside the repository checkout")

    memo: _Bindings = {}
    module_bindings = [binding for node in tree.body if not isinstance(
        node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef))
        for binding in _assignments(node, memo)]
    for scope, anchored in _checkout_scopes(tree, memo):
        subtrees = _subtree_names(module_bindings + _assignments(scope, memo), anchored)
        def is_anchored(expr: ast.AST, anchored: set[str] = anchored) -> bool:
            return _is_anchored(expr, anchored)

        for node in ast.walk(scope):
            if isinstance(node, ast.Call):
                func = node.func
                target = None
                if (isinstance(func, ast.Attribute) and isinstance(func.value, ast.Name)
                        and (func.value.id, func.attr) in _DELETING_FUNCTIONS):
                    target = node.args[0] if node.args else None
                elif isinstance(func, ast.Name) and func.id == "rmtree":
                    target = node.args[0] if node.args else None
                elif isinstance(func, ast.Attribute) and func.attr in _DELETING_METHODS:
                    target = func.value
                elif (isinstance(func, ast.Attribute)
                      and func.attr in ("addCleanup", "addClassCleanup") and node.args):
                    callback = node.args[0]
                    if (isinstance(callback, ast.Attribute) and isinstance(callback.value, ast.Name)
                            and (callback.value.id, callback.attr) in _DELETING_FUNCTIONS) or (
                            isinstance(callback, ast.Name) and callback.id == "rmtree"):
                        target = node.args[1] if len(node.args) > 1 else None
                    elif isinstance(callback, ast.Attribute) and callback.attr in _DELETING_METHODS:
                        target = callback.value
                if target is not None and is_anchored(target):
                    report(node, f"deletes a path inside the repository checkout: "
                                 f"{ast.unparse(target)}")
            elif isinstance(node, ast.List):
                check_make_run(node, scope, is_anchored, anchored, subtrees)
    findings.sort(key=lambda finding: finding[0])
    return [f"{label}:{line}: {message}" for line, message in findings]


def _makefile_literal_build_paths(text: str, label: str) -> list[str]:
    """Makefile lines that name the checkout's build/ tree literally.

    Every output a recipe or variable makes must derive from BUILD_ROOT, so a default
    run writes beneath build/ and an overridden run writes beneath the caller's root.
    Comments, help text and the error messages that describe the default are not
    recipes and are skipped; `tests/fixtures/.../build/` is a source fixture, not an output.
    """
    findings: list[str] = []
    for number, line in enumerate(text.splitlines(), 1):
        stripped = line.lstrip()
        if (stripped.startswith("#") or stripped.startswith("HELP_DESCRIPTION_")
                or "$(error" in line or "$(warning" in line):
            continue
        if _LITERAL_BUILD_PATH.search(line):
            findings.append(f"{label}:{number}: {line.strip()}")
    return findings


#: sdl3vk.c includes its GPU capture selftest from this file, which holds test code and
#: nothing else, so the scan covers the whole file.
_SDL3VK_C = "src/rt/gpu_sdl3vk/sdl3vk_selftest.inc"
#: One C comment, string literal or character literal. Literals are matched whole, so a
#: `//` or `/*` inside a string is never taken for a comment.
_C_LEXEME = re.compile(r"//[^\n]*|/\*.*?\*/|\"(?:[^\"\\\n]|\\.)*\"|'(?:[^'\\\n]|\\.)*'", re.S)
#: A string literal, as its raw C spelling, that names the checkout's build/ tree: exactly
#: `build`, or a `build` segment that starts the literal or follows a space, `>`, `=`, `:`,
#: a slash or a backslash and is followed by a separator. That covers `build/x`, `build\\x`,
#: the cwd-relative `%s\\build\\name` form the HLE selftest used, and a shell `> build/x`.
#: A build segment glued to a format conversion (`%s%cbuild%c`) is not matched: those are
#: built under a temporary root by the tests that use them.
_C_BUILD_LITERAL = re.compile(r"^build$|(?:^|[\s>=:/\\])build(?:/|\\\\)")
#: The macro's own default is the one place the scan allows the bare build root.
_C_BUILD_ROOT_DEFAULT = re.compile(r"^\s*#\s*define\s+SR_SELFTEST_BUILD_ROOT\b")
#: Literal spellings a test keeps on purpose, each with its reason. Every entry must still
#: occur in its file, so a stale entry fails instead of quietly allowing a new write.
_C_KEPT_BUILD_LITERALS: dict[tuple[str, str], str] = {
    (_SDL3VK_C, "build/snapshots/frame_0012.ppm"):
        "product default compared against sr_fbcap_path(): a string check, nothing is written",
    (_SDL3VK_C, "build/snapshots"):
        "product FBSNAP directory, cwd-relative: sdl3vk_capture_selftest runs in a scratch "
        "working directory beneath SR_SELFTEST_BUILD_ROOT, so it resolves only there",
    (_SDL3VK_C, "build/snapshots/selftest_frame.ppm"):
        "FBSNAP publication target, cwd-relative inside the same scratch working directory",
    (_SDL3VK_C, "build"):
        "cwd-relative removal (cap_test_rmdir), acting only inside the same scratch working "
        "directory, never the checkout's build/",
    ("tests/native/test_launch_resolution.c", "build"):
        "strstr() over the product's resolved executable path: a string read, nothing is written",
    ("tests/native/test_package_builder.c", "build"):
        "a build-log stage name the parser must not accept: a string compare, nothing is written",
}


def _test_only_c_sources() -> list[tuple[str, str, int]]:
    """(repo-relative label, source text, first line) for each test-only C source."""
    sources: list[tuple[str, str, int]] = []
    for path in (sorted((ROOT / "tests" / "native").glob("*.c"))
                 + sorted((ROOT / "src" / "rt").glob("*selftest*.c"))):
        sources.append((path.relative_to(ROOT).as_posix(), path.read_text(encoding="utf-8"), 1))
    sources.append((_SDL3VK_C, (ROOT / _SDL3VK_C).read_text(encoding="utf-8"), 1))
    return sources


def _c_build_literal_hits(source: str, first_line: int = 1) -> list[tuple[int, str, str]]:
    """(line, raw spelling, physical line) for each string literal naming the build/ tree.

    Comments and character literals are skipped; the literal is taken as spelled in the
    source, so `"build\\\\x"` is reported as `build\\\\x`.
    """
    lines = source.splitlines()
    hits: list[tuple[int, str, str]] = []
    for match in _C_LEXEME.finditer(source):
        lexeme = match.group(0)
        if not lexeme.startswith('"'):
            continue
        raw = lexeme[1:-1]
        if not _C_BUILD_LITERAL.search(raw):
            continue
        offset = source.count("\n", 0, match.start())
        hits.append((offset + first_line, raw, lines[offset]))
    return hits


def _c_build_literal_findings(source: str, label: str, first_line: int = 1) -> list[str]:
    """Literals that write under the checkout's build/ tree, not counting reasoned keeps."""
    findings: list[str] = []
    for number, raw, line in _c_build_literal_hits(source, first_line):
        if _C_BUILD_ROOT_DEFAULT.match(line) or (label, raw) in _C_KEPT_BUILD_LITERALS:
            continue
        findings.append(f"{label}:{number}: {line.strip()}")
    return findings


class CheckoutDeletionGuardTests(unittest.TestCase):
    """No test may delete from, or build into, the real checkout's build/ or logs/ trees.

    A developer's checkout keeps private title builds and packages under build/ and
    run logs under logs/. A test that cleans those trees, or runs a Make probe that
    writes there, destroys or invalidates them on every suite run; tools/test_build_truth.py
    once ran `clean-all` against the checkout itself, and several probes parsed the
    Makefile with the checkout's BUILD_ROOT. These scans keep that class of test from
    returning, and keep the Makefile's own outputs under BUILD_ROOT.
    """

    def test_no_test_deletes_from_or_builds_into_the_real_checkout(self) -> None:
        findings: list[str] = []
        for path in _suite_test_files():
            findings.extend(_scan_for_checkout_damage(
                path.read_text(encoding="utf-8"), path.relative_to(ROOT).as_posix()))
        self.assertEqual(
            findings, [],
            "tests delete from or build into the real repository checkout; point them at a "
            "scratch tree (tempfile, _run_scratch_make, or BUILD_ROOT=<scratch> on every "
            "Make run):\n" + "\n".join(findings),
        )

    def test_makefile_writes_only_beneath_build_root(self) -> None:
        findings: list[str] = []
        for path in [ROOT / "Makefile", *sorted((ROOT / "mk").glob("*.mk"))]:
            findings.extend(_makefile_literal_build_paths(
                path.read_text(encoding="utf-8"), path.relative_to(ROOT).as_posix()))
        self.assertEqual(
            findings, [],
            "Makefile outputs name the checkout's build/ tree literally; derive them from "
            "$(BUILD_ROOT) so a scratch BUILD_ROOT redirects every write:\n" + "\n".join(findings),
        )

    def test_makefile_literal_scan_names_each_hardcoded_build_path(self) -> None:
        makefile = textwrap.dedent('''\
            BUILD_ROOT ?= build
            PLAYER_EXE ?= build/nakagawa_player$(EXE_EXT)
            ASSET := tests/fixtures/psp_oracle/build/nakagawa_psp_oracle.elf
            OUT := $(BUILD_ROOT)/x
            # build/comment is documentation
            $(error the checkout's build/ tree is refused)
            mk: ; $(PYTHON) -c "from pathlib import Path; Path('build').mkdir()"
        ''')
        findings = _makefile_literal_build_paths(makefile, "case.mk")
        self.assertEqual([int(f.split(":")[1]) for f in findings], [2, 7], "\n".join(findings))

    def test_test_only_c_writes_only_beneath_selftest_build_root(self) -> None:
        """Test-only C writes go through SR_SELFTEST_BUILD_ROOT, never a literal build/.

        A scratch run (BUILD_ROOT=<scratch>) must not create, modify or delete anything in the
        checkout. The Makefile passes -DSR_SELFTEST_BUILD_ROOT=$(BUILD_ROOT) to each of these
        binaries; a literal build/ path would silently ignore that and write into the checkout.
        """
        findings: list[str] = []
        for label, source, first_line in _test_only_c_sources():
            findings.extend(_c_build_literal_findings(source, label, first_line))
        self.assertEqual(
            findings, [],
            "test-only C sources name the checkout's build/ tree literally; build each scratch "
            "path from SR_SELFTEST_BUILD_ROOT (for example SR_SELFTEST_BUILD_ROOT \"/name\"), or "
            "run a product default from a scratch working directory:\n" + "\n".join(findings),
        )

    def test_c_build_literal_allowlist_entries_still_occur(self) -> None:
        present = {
            (label, raw)
            for label, source, first_line in _test_only_c_sources()
            for _, raw, _ in _c_build_literal_hits(source, first_line)
        }
        stale = sorted(f"{label} {raw!r}" for label, raw in _C_KEPT_BUILD_LITERALS
                       if (label, raw) not in present)
        self.assertEqual(stale, [], "kept build/ literals no longer occur; drop them from "
                         "_C_KEPT_BUILD_LITERALS:\n" + "\n".join(stale))

    def test_test_only_compiles_pass_the_selftest_build_root(self) -> None:
        """Each Makefile compile of a test-only source passes -DSR_SELFTEST_BUILD_ROOT.

        The C scan proves no source names build/ literally; this proves the Makefile feeds
        the macro. Without the define a scratch run would silently fall back to "build".
        """
        source_names = ("vfpu_tables_selftest.c", "fbcap_selftest.c", "cpu_lle_selftest.c",
                        "gpu_coherence_selftest.c", "gpu_capture_selftest.c")
        native = re.compile(r"tests/native/test_(?!ui_clip\.c)\w+\.c")
        define = r'-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\"'
        checked: list[str] = []
        missing: list[str] = []
        for number, command in _logical_lines(read_makefile(ROOT)):
            if "$(CC)" not in command:
                continue
            if not (native.search(command) or any(name in command for name in source_names)):
                continue
            checked.append(command)
            if define not in command:
                missing.append(f"Makefile:{number}: {command.strip()}")
        # Vacuity guard: the scan must actually reach the selftest and native test compiles.
        self.assertTrue(any("vfpu_tables_selftest.c" in c for c in checked), "no vfpu compile seen")
        self.assertTrue(any("tests/native/test_xb_parser.c" in c for c in checked),
                        "no native test compile seen")
        self.assertEqual(missing, [], "test-only compile commands without " + define + ":\n"
                         + "\n".join(missing))

    def test_c_build_literal_scan_names_each_hardcoded_path(self) -> None:
        source = textwrap.dedent(r'''
            #ifndef SR_SELFTEST_BUILD_ROOT
            #define SR_SELFTEST_BUILD_ROOT "build"
            #endif
            /* "build/in a comment is documentation" */
            // "build/in a line comment"
            static const char *a = "build/x.json";
            static const char *b = "build\\argv_echo_helper.exe";
            static const char *c = "build";
            static const wchar_t *d = L"build/wide.bin";
            static const char *e = SR_SELFTEST_BUILD_ROOT "/fine.json";
            static const char *f = "builder/x";
            static const char *g = "mybuild/x";
            static const char h = '"';
            static const char *i = "%s\\build\\archive_vfs_%lu";
            static const char *j = "%s%cbuild%cdisplay-smoke";
        ''')
        findings = _c_build_literal_findings(source, "case.c")
        self.assertEqual(
            [int(finding.split(":")[1]) for finding in findings],
            [7, 8, 9, 10, 15],
            "\n".join(findings),
        )

    def test_each_scan_reads_its_own_source_bindings(self) -> None:
        """The bindings kept during one scan (#4167) never answer for another source.

        The two sources differ only in what `self.target` is bound to, on the same line, so
        bindings carried over from the first scan would hide the second's deletion.
        """
        template = (
            "import shutil\nimport tempfile\nfrom pathlib import Path\n"
            "ROOT = Path(__file__).resolve().parent\n\n\n"
            "class Case:\n"
            "    def setUp(self):\n"
            "        self.target = {value}\n\n"
            "    def test_cleanup(self):\n"
            "        target = self.target\n"
            "        shutil.rmtree(target)\n"
        )
        scratch = template.format(value="Path(tempfile.mkdtemp())")
        checkout = template.format(value="ROOT / 'build'")
        for _round in range(2):
            self.assertEqual(_scan_for_checkout_damage(scratch, "scratch.py"), [])
            findings = _scan_for_checkout_damage(checkout, "checkout.py")
            self.assertEqual(len(findings), 1, findings)
            self.assertIn("checkout.py:13: deletes a path inside the repository checkout: target",
                          findings[0])

    def test_scan_reports_each_destructive_shape(self) -> None:
        source = textwrap.dedent('''
            import os, shutil, subprocess
            from pathlib import Path
            ROOT = Path(__file__).resolve().parents[1]
            BUILD = ROOT / "build"

            class Case:
                def setUp(self):
                    self.logs = ROOT / "logs"

                def test_offenders(self):
                    subprocess.run([self.make, "--no-print-directory", "clean-all"], cwd=ROOT)
                    subprocess.run([self.make, "tidy", f"BUILD_ROOT={BUILD}", "LOG_DIR=/x"], cwd=ROOT)
                    shutil.rmtree(BUILD / "sub")
                    doomed = ROOT / "build" / "title"
                    shutil.rmtree(doomed, ignore_errors=True)
                    (self.logs / "recomp_err.log").unlink()
                    self.addCleanup(shutil.rmtree, doomed, True)
                    os.remove(self.logs / "stdout_run.log")
                    subprocess.run([self.make, "GAME_NAME=hst", "--eval", "v: ; @echo", "v"], cwd=ROOT)
                    subprocess.run([cast(str, self.make), "clean-all"], cwd=ROOT)
                    subprocess.run([os.fspath(self.make), "distclean"], cwd=ROOT)
        ''')
        findings = _scan_for_checkout_damage(source, "case.py")
        self.assertEqual(
            [int(finding.split(":")[1]) for finding in findings],
            [12, 12, 13, 14, 16, 17, 18, 19, 20, 21, 21, 22, 22],
            "\n".join(findings),
        )
        self.assertIn("without a scratch BUILD_ROOT=", findings[0])
        self.assertIn("without a scratch LOG_DIR=", findings[1])
        self.assertIn("BUILD_ROOT inside the repository checkout", findings[2])
        self.assertIn("without a scratch BUILD_ROOT=", findings[8])
        # The suite's own idiom wraps the program: cast(str, self.make), os.fspath(make).
        self.assertIn("['clean-all'] without a scratch BUILD_ROOT=", findings[9])
        self.assertIn("['distclean'] without a scratch LOG_DIR=", findings[12])

    def test_scan_reports_each_unscratched_make_run(self) -> None:
        source = textwrap.dedent('''
            import subprocess, tempfile
            from pathlib import Path
            ROOT = Path(__file__).resolve().parents[1]

            class Case:
                def test_probes(self):
                    subprocess.run([self.make, "--no-print-directory", "player"], cwd=ROOT)
                    subprocess.run([self.make, "help"], cwd=ROOT)
                    subprocess.run([self.make, "-n", "player", f"BUILD_ROOT={ROOT / 'build'}"], cwd=ROOT)
                    scratch = Path(tempfile.mkdtemp())
                    subprocess.run([self.make, "player", f"BUILD_ROOT={scratch}"], cwd=ROOT)
                    subprocess.run([self.make, "player", f"BUILD_ROOT={scratch}", "PLAYER_EXE=build/x.exe"], cwd=ROOT)
                    subprocess.run([self.make, "-C", str(ROOT / "tests" / "fixtures"), "all"], cwd=ROOT)
                    subprocess.run([self.make, "all"], cwd=scratch)
                    argv = [self.make, "--no-print-directory", "gpu-selftest-status"]
                    self.assertEqual(argv, [self.make, "all"])
                    subprocess.run([os.fspath(self.make), "player"], cwd=ROOT)
                    subprocess.run([self.make, "-C", str(ROOT), "player"])
                    subprocess.run([self.make, f"--directory={ROOT}", "player"], cwd=scratch)
                    subprocess.run([cast(str, self.make), "-C", str(ROOT), "player", f"BUILD_ROOT={scratch}"])
                    checkout = ROOT.resolve()
                    subprocess.run([self.make, "-C", checkout, "player"])
        ''')
        findings = _scan_for_checkout_damage(source, "case.py")
        self.assertEqual(
            [int(finding.split(":")[1]) for finding in findings],
            [8, 10, 13, 16, 18, 19, 20, 23],
            "\n".join(findings),
        )
        self.assertIn("without a scratch BUILD_ROOT=", findings[0])
        self.assertIn("with BUILD_ROOT inside the repository checkout", findings[1])
        self.assertIn("passes PLAYER_EXE= a checkout build/ path", findings[2])
        # A wrapped program, and a -C that names the checkout itself, are runs there.
        for finding in findings[4:]:
            self.assertIn("without a scratch BUILD_ROOT=", finding)

    def test_scan_accepts_scratch_trees_and_read_only_checkout_use(self) -> None:
        source = textwrap.dedent('''
            import shutil, subprocess, tempfile
            from pathlib import Path
            ROOT = Path(__file__).resolve().parents[1]

            class Case:
                def test_scratch(self):
                    scratch = Path(tempfile.mkdtemp())
                    self.addCleanup(shutil.rmtree, scratch, True)
                    subprocess.run([self.make, "clean-all", f"BUILD_ROOT={scratch / 'b'}",
                                    f"LOG_DIR={scratch / 'l'}"], cwd=ROOT)
                    (scratch / "x.o").unlink()
                    text = read_makefile(ROOT)
                    targets = ("clean", "clean-all")
                    subprocess.run([self.make, "help"], cwd=ROOT)
                    subprocess.run([self.make, "GAME_NAME=hst", f"BUILD_ROOT={scratch}", "v"], cwd=ROOT)
                    subprocess.run([self.make, "--no-print-directory", "player"], cwd=self.clone)
                    subprocess.run([self.make, "-C", str(ROOT.parent / "other"), "all"])
                    subprocess.run([os.fspath(self.make), "-C", str(ROOT / "tests" / "fixtures"), "all"])
                    fixture_tree = Path(__file__).resolve().parents[1] / "tests" / "fixtures" / "probe"
                    subprocess.run([make, "-C", str(fixture_tree)])
        ''')
        self.assertEqual(_scan_for_checkout_damage(source, "case.py"), [])


class DoctorRefusesTrackedCodeCaptureTests(unittest.TestCase):
    """A .nkcap holds bytes of the user's own game RAM (#1933); a tracked one fails the doctor."""

    def test_a_tracked_code_capture_fails_the_repository_contract(self):
        import nk_doctor_checks
        import nk_doctor_core

        git = shutil.which("git")
        if not git:
            self.skipTest("git is required")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run([git, "init", "-q"], cwd=root, check=True)
            (root / "code_capture_08800000_0123456789abcdef.nkcap").write_bytes(b"NKCODE01")
            subprocess.run([git, "add", "-f", "."], cwd=root, check=True)
            report = nk_doctor_core.Report(root, "build")
            nk_doctor_checks.check_repository_contract(report)
        tracked = [r for r in report.results if r.code == "GIT_TRACKED_PRIVATE"]
        self.assertEqual([r.status for r in tracked], ["FAIL"])
        self.assertIn(".nkcap", tracked[0].detail or "")

    def test_a_tracked_dump_profile_or_database_fails_the_repository_contract(self):
        import nk_doctor_checks
        import nk_doctor_core

        git = shutil.which("git")
        if not git:
            self.skipTest("git is required")
        for name in ("crash.dmp", "session.psess", "index.sqlite"):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                subprocess.run([git, "init", "-q"], cwd=root, check=True)
                (root / name).write_bytes(b"synthetic")
                subprocess.run([git, "add", "-f", "."], cwd=root, check=True)
                report = nk_doctor_core.Report(root, "build")
                nk_doctor_checks.check_repository_contract(report)
                tracked = [r for r in report.results if r.code == "GIT_TRACKED_PRIVATE"]
                self.assertEqual([r.status for r in tracked], ["FAIL"])
                self.assertIn(name, tracked[0].detail or "")

    def test_the_doctor_refuses_every_extension_the_history_audit_forbids(self):
        import history_audit
        import nk_doctor_core

        self.assertEqual(history_audit.FORBIDDEN_EXTENSIONS - nk_doctor_core.PRIVATE_EXTENSIONS, set())


class LinkerSpellingTests(unittest.TestCase):
    """Unused-section removal is spelled by the linker, not the compiler: GNU ld and the MinGW
    linker take --gc-sections, Apple's ld64 rejects it and takes -dead_strip (#329). Every link
    line names LD_GC_SECTIONS, which the Makefile chooses from HOST_KIND."""

    RAW = "-Wl,--gc-sections"

    def _make_texts(self) -> dict[str, str]:
        paths = [ROOT / "Makefile", *sorted((ROOT / "mk").glob("*.mk"))]
        return {path.relative_to(ROOT).as_posix(): path.read_text(encoding="utf-8")
                for path in paths}

    def test_no_link_line_names_the_gnu_spelling(self) -> None:
        offenders = []
        for name, text in self._make_texts().items():
            for number, line in enumerate(text.splitlines(), 1):
                if self.RAW in line and not line.startswith("LD_GC_SECTIONS :="):
                    offenders.append(f"{name}:{number}: {line.strip()}")
        self.assertEqual(offenders, [], "use $(LD_GC_SECTIONS) on link lines")
        users = sum(text.count("$(LD_GC_SECTIONS)") for text in self._make_texts().values())
        self.assertGreaterEqual(users, 25)

    def test_each_host_kind_gets_its_linker_spelling(self) -> None:
        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            self.skipTest("GNU Make is required")
        with tempfile.TemporaryDirectory(prefix="nakagawa-linker-spelling-") as temp:
            # Windows_NT takes the same branch as Linux; each probe parses the whole Makefile,
            # so the cases that choose differently are the ones probed. OS= clears Windows' own
            # OS variable, so the Makefile derives a build for the host itself on a POSIX host as
            # it does there; a Mac building for Android links with the NDK's lld, which takes the
            # GNU spelling.
            # ld64 spells the link map -map, and a Mac's run path starts at @loader_path (#3390).
            cases = (("Darwin", "OS=", "-Wl,-dead_strip", "-Wl,-map,probe.map", "@loader_path"),
                     ("Linux", "OS=", "-Wl,--gc-sections", "-Wl,-Map,probe.map", "$ORIGIN"),
                     ("Darwin", "NK_TARGET=android", "-Wl,--gc-sections", "-Wl,-Map,probe.map", None))

            def probe(index: int, host: str, target: str) -> subprocess.CompletedProcess:
                root = _job_root(Path(temp), index)
                return subprocess.run(
                    [make, "--no-print-directory", "GAME_NAME=probe",
                     f"BUILD_ROOT={root.as_posix()}",
                     f"BUILD_DIR={root.as_posix()}", f"HOST_KIND={host}", target,
                     "LINK_MAP=probe.map",
                     "--eval", "nkprobe: ; @echo LD_GC_SECTIONS=$(LD_GC_SECTIONS); "
                               "echo LINK_MAP_ARG=$(LINK_MAP_ARG); "
                               "echo RUNPATH=$(PLAYER_RUNPATH_FLAGS); "
                               "echo DARWIN_SOURCE=$(filter -D_DARWIN_C_SOURCE,$(CFLAGS))",
                     "nkprobe"],
                    cwd=ROOT, capture_output=True, text=True, check=False,
                )

            runs = _concurrently(
                lambda case: probe(case[0], case[1][0], case[1][1]), list(enumerate(cases)))
            for (host, target, expected, link_map, origin), run in zip(cases, runs, strict=True):
                with self.subTest(host=host, target=target):
                    completed = run.result()
                    self.assertEqual(completed.returncode, 0,
                                     completed.stdout + completed.stderr)
                    lines = completed.stdout.splitlines()
                    self.assertIn(f"LD_GC_SECTIONS={expected}", lines)
                    self.assertIn(f"LINK_MAP_ARG={link_map}", lines)
                    self.assertIn(f"RUNPATH=-Wl,-rpath,{origin}" if origin else "RUNPATH=", lines)
                    # Only a build for the Mac itself needs the Darwin declarations back.
                    define = "-D_DARWIN_C_SOURCE" if origin == "@loader_path" else ""
                    self.assertIn(f"DARWIN_SOURCE={define}", lines)

    def test_the_vendored_libav_headers_come_before_an_installed_one(self) -> None:
        """Homebrew's prefix holds FFmpeg's libavutil/ beside the Vulkan headers, so a compile
        line that names the SDK's folder first takes the wrong libavutil/common.h (#3390)."""
        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            self.skipTest("GNU Make is required")
        with tempfile.TemporaryDirectory(prefix="nakagawa-libav-order-") as temp:
            root = Path(temp).as_posix()
            completed = subprocess.run(
                [make, "--no-print-directory", "-n", "-B", "GAME_NAME=probe", "OS=", "CC=gcc",
                 f"PYTHON={Path(sys.executable).as_posix()}", f"VULKAN_SDK={root}/sdk",
                 f"BUILD_ROOT={root}", f"BUILD_DIR={root}", "--eval",
                 "nk-preprocess-probe: ; $(call VERIFY_PREPROCESS,recomp)", "nk-preprocess-probe",
                 "runtime-objects", "atrac3p-selftest", "atrac3p-bridge-selftest",
                 "videocodec-selftest", "hle-thread-selftest-build", "psmf-media-selftest",
                 "psmf-media-selftest-csc-mutant", "psmf-media-focused-selftest"],
                cwd=ROOT, capture_output=True, text=True, check=False,
            )
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        vendored, sdk = "-Isrc/rt/atrac3p/libavutil ", f'-I"{root}/sdk/include"'
        lines = completed.stdout.replace("\\\n", " ").splitlines()
        for output in ("default_recomp.i", "psmf_media_selftest.exe",
                       "psmf_media_selftest_csc_mutant.exe", "hle_focus_media_stubs.o",
                       "psmf_media_focused_selftest.exe"):
            with self.subTest(output=output):
                recipes = [line for line in lines if f"-o {root}/{output}" in line]
                self.assertEqual(len(recipes), 1)
                recipe = recipes[0]
                self.assertIn(vendored, recipe)
                self.assertIn(sdk, recipe)
                self.assertLess(recipe.index(vendored), recipe.index(sdk))
        commands = [line for line in lines if vendored in line and sdk in line]
        self.assertGreater(len(commands), 60)
        self.assertEqual([line[-120:] for line in commands if line.index(vendored) > line.index(sdk)], [])

    def test_the_build_host_is_detected_when_not_given(self) -> None:
        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            self.skipTest("GNU Make is required")
        with tempfile.TemporaryDirectory(prefix="nakagawa-linker-host-") as temp:
            environment = {key: value for key, value in os.environ.items()
                           if key != "HOST_KIND"}
            completed = subprocess.run(
                [make, "--no-print-directory", "GAME_NAME=probe",
                 f"BUILD_ROOT={Path(temp).as_posix()}", f"BUILD_DIR={Path(temp).as_posix()}",
                 "--eval", "nkprobe: ; @echo HOST_KIND=$(HOST_KIND)", "nkprobe"],
                cwd=ROOT, capture_output=True, text=True, check=False, env=environment,
            )
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        expected = {"win32": "Windows_NT", "linux": "Linux", "darwin": "Darwin"}.get(sys.platform)
        if expected is None:
            self.skipTest(f"no expectation for {sys.platform}")
        self.assertIn(f"HOST_KIND={expected}", completed.stdout.splitlines())


class PspDisplaySizeHeaderTests(unittest.TestCase):
    """The PSP screen size has one definition, ``src/core/nk_display_size.h``.

    The window, the presenter, the VR quad and the player's hero art each carried a private
    copy of 480 and 272 (audit 2026-11-17). They now take both from the shared header, by a
    relative include, so no compile line needs an include directory for it.
    """

    HEADER = ROOT / "src" / "core" / "nk_display_size.h"
    USERS: ClassVar[dict[str, tuple[str, ...]]] = {
        "src/rt/gui.c": ("#define PSP_W NK_PSP_DISPLAY_WIDTH", "#define PSP_H NK_PSP_DISPLAY_HEIGHT"),
        "src/rt/gpu_sdl3vk/sdl3vk.c": ("#define PSP_W NK_PSP_DISPLAY_WIDTH",
                                       "#define PSP_H NK_PSP_DISPLAY_HEIGHT"),
        "src/rt/xr/nk_xr_layout.h": ("#define NK_XR_PSP_WIDTH NK_PSP_DISPLAY_WIDTH_F",
                                     "#define NK_XR_PSP_HEIGHT NK_PSP_DISPLAY_HEIGHT_F"),
        "src/ui/nk_ui_theme.h": (
            "#define NK_UI_HERO_ASPECT (NK_PSP_DISPLAY_HEIGHT_F / NK_PSP_DISPLAY_WIDTH_F)",),
    }

    def test_the_header_defines_the_size_in_integer_and_float_form(self) -> None:
        defines = dict(re.findall(r"^#define (NK_PSP_DISPLAY_\w+) (\S+)$",
                                  self.HEADER.read_text(encoding="utf-8"), re.MULTILINE))
        self.assertEqual(defines, {
            "NK_PSP_DISPLAY_WIDTH": "480", "NK_PSP_DISPLAY_HEIGHT": "272",
            "NK_PSP_DISPLAY_WIDTH_F": "480.0f", "NK_PSP_DISPLAY_HEIGHT_F": "272.0f",
        })

    def test_each_user_takes_its_size_from_the_header(self) -> None:
        for path, lines in self.USERS.items():
            with self.subTest(path=path):
                text = (ROOT / path).read_text(encoding="utf-8")
                include = re.search(r'^#include "((?:\.\./)+core/nk_display_size\.h)"', text,
                                    re.MULTILINE)
                self.assertIsNotNone(include, f"{path} does not include the shared header")
                assert include is not None
                # The include resolves from the including file's own directory.
                self.assertEqual(((ROOT / path).parent / include.group(1)).resolve(),
                                 self.HEADER.resolve())
                for line in lines:
                    self.assertIn(line, text)


if __name__ == "__main__":
    unittest.main()
