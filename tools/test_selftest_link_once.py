# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The production-HLE selftest is linked once per set of inputs, never from stale ones (#4094).

``mk/selftests.mk`` makes ``hle_thread_selftest.exe`` a file target that is linked again when a file
it compiled changed, or when the command line differs from the one recorded after its last link.
These cases run the real ``hle-thread-selftest-build`` rule with a stand-in compiler that records
every invocation, so no 81k-line harness is compiled: they count links and prove that each input
that must force one does (a flag, the compiler, a header the compiler read), and that an unchanged
second run links nothing. A case that reused the old executable after such a change would fail.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import textwrap
import time
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import scratch_dir  # noqa: E402

#: The stand-in compiler logs every call and writes GCC-style dependencies for each object.
STUB = textwrap.dedent(
    """\
    import os, sys
    args = sys.argv[1:]
    out = args[args.index("-o") + 1] if "-o" in args else None
    kind = "compile" if "-c" in args else "link"
    with open(os.environ["NK_STUB_LOG"], "a", encoding="utf-8") as log:
        log.write(kind + " " + (out or "") + "\\n")
    if out:
        with open(out, "w", encoding="utf-8") as handle:
            handle.write("stub")
        if out.endswith(".exe") and os.environ.get("NK_STUB_EXE") and "-c" not in args:
            import shutil
            shutil.copy(os.environ["NK_STUB_EXE"], out)
    if "-MF" in args:
        target = args[args.index("-MT") + 1]
        dep = args[args.index("-MF") + 1]
        source = args[args.index("-c") + 1]
        header = os.environ["NK_STUB_HEADER"] if source == "tests/native/hle_thread_selftest.c" else ""
        with open(dep, "w", encoding="utf-8") as handle:
            handle.write(target + ": " + header + "\\n")
    """
)


def make_tool() -> str:
    make = shutil.which("mingw32-make") or shutil.which("make")
    if make is None:
        raise unittest.SkipTest("no make on this host")
    return make


class HleSelftestLinkOnceTests(unittest.TestCase):
    scratch: scratch_dir.TemporaryDirectory | None = None
    make: str
    tmp: Path
    header: Path
    standin: Path | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.make = make_tool()
        cls.scratch = scratch_dir.TemporaryDirectory(prefix="nakagawa_link_once_")
        cls.tmp = Path(cls.scratch.name)
        for name in ("cc_a.py", "cc_b.py"):
            (cls.tmp / name).write_text(STUB, encoding="utf-8")
        cls.header = cls.tmp / "extra.h"
        cls.header.write_text("// a header the compiler read\n", encoding="utf-8")
        cls.standin = None
        gcc = shutil.which("gcc")
        if gcc is not None:
            source = cls.tmp / "standin.c"
            source.write_text(
                "#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n"
                "int main(int c, char **v) { printf(\"standin-ran\"); "
                "for (int i = 1; i < c; i++) printf(\" %s\", v[i]); puts(\"\"); "
                "if (c == 1 && getenv(\"NK_STANDIN_FAIL\")) return 7; "
                "return c > 1 && strcmp(v[1], \"fail\") == 0 ? 7 : 0; }\n",
                encoding="utf-8",
            )
            built = subprocess.run([gcc, str(source), "-o", str(cls.tmp / "standin.exe")], capture_output=True, text=True)
            if built.returncode == 0:
                cls.standin = cls.tmp / "standin.exe"

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.scratch is not None:
            cls.scratch.cleanup()
            cls.scratch = None

    def build(self, tree: str, *, cc: str = "cc_a.py", extra: tuple[str, ...] = ()) -> list[str]:
        """Run ``hle-thread-selftest-build`` in the build tree ``tree``; the logged calls, in order."""
        result, calls = self.run_build(tree, cc=cc, extra=extra)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return calls

    def run_build(self, tree: str, *, cc: str = "cc_a.py", extra: tuple[str, ...] = ()
                  ) -> tuple[subprocess.CompletedProcess[str], list[str]]:
        """The same run, whatever its exit status: (the make run, the logged calls)."""
        build_root = self.tmp / tree
        build_root.mkdir(exist_ok=True)
        log = self.tmp / f"{tree}.log"
        log.write_text("", encoding="utf-8")
        env = {**os.environ, "NK_STUB_LOG": str(log), "NK_STUB_HEADER": self.header.as_posix()}
        # A path with spaces would split in the recipe, so fall back to the `python` the build itself uses.
        python = Path(sys.executable).as_posix() if " " not in sys.executable else "python"
        compiler = f"{python} {(self.tmp / cc).as_posix()}"
        result = subprocess.run(
            [self.make, "--no-print-directory", f"BUILD_ROOT={build_root.as_posix()}",
             f"BUILD_DIR={build_root.as_posix()}", f"CC={compiler}", "GAME_NAME=ci",
             "hle-thread-selftest-build", *extra],
            cwd=ROOT, capture_output=True, text=True, env=env, timeout=300,
        )
        # Calls that produce a file; the compiler is also asked for its version at every make start-up.
        return result, [call for call in log.read_text(encoding="utf-8").splitlines() if len(call.split()) > 1]

    @staticmethod
    def links(calls: list[str]) -> list[str]:
        return [call for call in calls if call.startswith("link ") and call.endswith("hle_thread_selftest.exe")]

    def test_unchanged_inputs_link_once(self) -> None:
        first = self.links(self.build("unchanged"))
        self.assertEqual(len(first), 1, "the first build links the executable once")
        second = self.build("unchanged")
        self.assertEqual(second, [], "an unchanged second run compiles and links nothing")

    def test_a_flag_change_links_again_whatever_the_file_times_say(self) -> None:
        self.assertEqual(len(self.links(self.build("flag"))), 1)
        again = self.links(self.build("flag", extra=("HLE_THREAD_SELFTEST_FLAGS=-DNK_LINK_ONCE_PROBE",)))
        self.assertEqual(len(again), 1, "a define the link did not have must not reuse the old executable")
        self.assertEqual(self.build("flag", extra=("HLE_THREAD_SELFTEST_FLAGS=-DNK_LINK_ONCE_PROBE",)), [])
        back = self.links(self.build("flag"))
        self.assertEqual(len(back), 1, "dropping the define links the original command again")

    def test_a_different_compiler_links_again(self) -> None:
        self.assertEqual(len(self.links(self.build("compiler"))), 1)
        other = self.links(self.build("compiler", cc="cc_b.py"))
        self.assertEqual(len(other), 1, "a different compiler must not reuse the old executable")

    def test_a_newer_header_recompiles_its_object_and_relinks(self) -> None:
        self.assertEqual(len(self.links(self.build("header"))), 1)
        self.assertEqual(self.build("header"), [])
        newer = time.time() + 60  # later than the executable, whatever the builds' own times
        os.utime(self.header, (newer, newer))
        try:
            calls = self.build("header")
            again = self.links(calls)
            compiles = [line for line in calls if line.startswith("compile ")]
            self.assertEqual(len(compiles), 1, calls)
            self.assertTrue(compiles[0].endswith("/tests/native/hle_thread_selftest.o"), compiles)
        finally:
            earlier = time.time() - 60
            os.utime(self.header, (earlier, earlier))
        self.assertEqual(len(again), 1, "a header newer than the executable must relink it")

    def test_a_missing_dependency_rebuilds_only_its_object(self) -> None:
        if shutil.which("gcc") is None:
            self.skipTest("TOOLCHAIN_MISSING: gcc not on PATH")
        cases = (
            ("thread", "hle-thread-selftest-build", "HLE_THREAD_SELFTEST_INPUTS", (),
             "hle_thread_selftest", "hle_thread_selftest.exe"),
            ("title", "hle-title-selftest-one", "HLE_TITLE_SELFTEST_INPUTS", ("HLE_TITLE_CONFIG=fixture-a",),
             "hle-title-fixture-a", "hle_title_production_selftest_fixture-a.exe"),
        )
        for name, target, inputs, config, obj_dir, exe_name in cases:
            with self.subTest(target=target):
                root = self.tmp / name
                root.mkdir()
                header = root / "value.h"
                source = root / "value.c"
                other = root / "other.c"
                exe = root / exe_name
                header.write_text("#define VALUE 4\n", encoding="utf-8")
                source.write_text(
                    '#include "value.h"\n#include <stdio.h>\nint other(void);\n'
                    'int main(void) { printf("%d\\n", VALUE + other()); return 0; }\n',
                    encoding="utf-8",
                )
                other.write_text("int other(void) { return 1; }\n", encoding="utf-8")
                command = [
                    self.make, "--no-print-directory", f"BUILD_ROOT={root.as_posix()}",
                    f"BUILD_DIR={root.as_posix()}", "CC=gcc", "GAME_NAME=ci", "LIBS=",
                    f"{inputs}={source.as_posix()} {other.as_posix()}", *config, target,
                ]
                first = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=120)
                self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
                self.assertEqual(subprocess.check_output([str(exe)], text=True, timeout=10).strip(), "5")

                objects = root / "selftest-obj" / obj_dir
                dep = objects / "abs" / "value.d"
                self.assertIn("value.h", dep.read_text(encoding="utf-8"))
                dep.unlink()
                self.assertTrue(dep.with_suffix(".o").is_file())
                self.assertTrue((objects / "compile.cmd").is_file())
                header.write_text("#define VALUE 7\n", encoding="utf-8")
                repaired = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=120)
                self.assertEqual(repaired.returncode, 0, repaired.stdout + repaired.stderr)
                self.assertEqual(subprocess.check_output([str(exe)], text=True, timeout=10).strip(), "8")
                self.assertIn(f" -c {source.as_posix()} ", repaired.stdout)
                self.assertNotIn(f" -c {other.as_posix()} ", repaired.stdout)
                self.assertIn("value.h", dep.read_text(encoding="utf-8"))

    def test_a_missing_extra_object_is_not_served_from_the_old_executable(self) -> None:
        """An object the link names (HLE_THREAD_SELFTEST_EXTRA) is a prerequisite: with it gone, make
        must not report the old executable current. Here nothing builds the object, so the run
        fails naming it; a rule that builds it would run that rule and link again."""
        extra = self.tmp / "extra_object.o"
        extra.write_text("object", encoding="utf-8")
        named = (f"HLE_THREAD_SELFTEST_EXTRA={extra.as_posix()}",)
        self.assertEqual(len(self.links(self.build("object", extra=named))), 1)
        self.assertEqual(self.build("object", extra=named), [], "an unchanged object links nothing")
        extra.unlink()
        result, calls = self.run_build("object", extra=named)
        self.assertEqual(self.links(calls), [], "make linked a program that names a missing object")
        self.assertNotEqual(result.returncode, 0, "a removed object let make call the old executable current")
        self.assertIn("extra_object.o", result.stdout + result.stderr)
        # With the object back, the executable is linked again from it, whatever the times say.
        extra.write_text("object", encoding="utf-8")
        self.assertEqual(len(self.links(self.build("object", extra=named))), 1,
                         "the object came back and the old executable was kept")

    def test_a_newer_extra_object_links_again(self) -> None:
        extra = self.tmp / "newer_object.o"
        extra.write_text("object", encoding="utf-8")
        named = (f"HLE_THREAD_SELFTEST_EXTRA={extra.as_posix()}",)
        self.assertEqual(len(self.links(self.build("newer", extra=named))), 1)
        later = time.time() + 60
        os.utime(extra, (later, later))
        try:
            again = self.links(self.build("newer", extra=named))
        finally:
            earlier = time.time() - 60
            os.utime(extra, (earlier, earlier))
        self.assertEqual(len(again), 1, "an object newer than the executable must relink it")

    def test_a_missing_record_links_again(self) -> None:
        self.assertEqual(len(self.links(self.build("record"))), 1)
        for leftover in (self.tmp / "record").glob("hle_thread_selftest.exe.link-record"):
            leftover.unlink()
        self.assertEqual(len(self.links(self.build("record"))), 1, "no recorded command: link again")

    def test_a_deleted_executable_is_linked_again(self) -> None:
        """Failing-before (#5963): under the global .SECONDARY make took the missing executable for
        current, linked nothing and reported success."""
        title = ("hle-title-selftest-one", "HLE_TITLE_CONFIG=fixture-a")
        extra: tuple[str, ...]
        for name, extra, executable in (
            ("deleted", ("-j4",), "hle_thread_selftest.exe"),
            ("deleted-title", ("-j4", *title), "hle_title_production_selftest_fixture-a.exe"),
        ):
            with self.subTest(executable=executable):
                if self.standin is None and extra != ("-j4",):
                    self.skipTest("TOOLCHAIN_MISSING: GCC stand-in unavailable")
                if self.standin is not None:
                    extra = (*extra, f"NK_STUB_EXE={self.standin.as_posix()}")
                self.build(name, extra=extra)
                self.assertEqual(self.build(name, extra=extra), [], "an unchanged second run links nothing")
                path = self.tmp / name / executable
                path.unlink()
                self.assertEqual(self.build(name, extra=extra), [f"link {path.as_posix()}"])
                self.assertTrue(path.is_file())

    def test_the_thread_and_title_goals_together_link_the_shared_executable_once(self) -> None:
        """Failing-before (#5963): under -j the title goal's sub-make linked the thread executable
        while the first make did, and both ran in one scratch folder."""
        if self.standin is None:
            self.skipTest("TOOLCHAIN_MISSING: GCC stand-in unavailable")
        result, calls = self.run_build("together", extra=(
            "-j4", f"NK_STUB_EXE={self.standin.as_posix()}", "hle-title-selftest", "hle-thread-selftest"))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        shared = f"link {(self.tmp / 'together').as_posix()}/hle_thread_selftest.exe"
        self.assertEqual(calls.count(shared), 1, [call for call in calls if call.startswith("link ")])
        ran = [line for line in result.stdout.splitlines() if line.startswith("standin-ran")]
        self.assertEqual(ran[:2], ["standin-ran", "standin-ran --title-config"], ran)
        # The order alone does not show the wait, because the stand-in ends at once. A thread run that
        # fails does: the title goal, named first, starts no program unless it did not wait.
        with mock.patch.dict(os.environ, {"NK_STANDIN_FAIL": "1"}):
            result, _calls = self.run_build("together", extra=(
                "-j4", f"NK_STUB_EXE={self.standin.as_posix()}", "hle-title-selftest", "hle-thread-selftest"))
        self.assertNotEqual(result.returncode, 0)
        ran = [line for line in result.stdout.splitlines() if line.startswith("standin-ran")]
        self.assertEqual(ran, ["standin-ran"], "the title programs ran without waiting for the thread program")

    def test_a_dry_run_records_nothing(self) -> None:
        self.build("dry", extra=("-n",))
        self.assertEqual(list((self.tmp / "dry").glob("hle_thread_selftest.exe*")), [])
        self.assertEqual(len(self.links(self.build("dry"))), 1, "a dry run before must not make the real link look done")

    def test_switching_back_to_cached_plain_objects_relinks_the_shared_executable(self) -> None:
        self.assertEqual(len(self.links(self.build("switch"))), 1)
        variant = ("HLE_AOT_BOUNDARY_SELFTEST=1",)
        self.assertEqual(len(self.links(self.build("switch", extra=variant))), 1)
        calls = self.build("switch")
        self.assertEqual(len(self.links(calls)), 1, "the last binary contains the AOT variant")
        self.assertFalse(any(line.startswith("compile ") for line in calls), calls)

    def test_generic_title_run_reuses_the_thread_link_and_configured_run_keeps_its_own(self) -> None:
        if self.standin is None:
            self.skipTest("TOOLCHAIN_MISSING: GCC stand-in unavailable")
        runner = (f"NK_STUB_EXE={self.standin.as_posix()}", "hle-title-selftest-one")
        first = self.build("combined", extra=runner)
        self.assertEqual(len(self.links(first)), 1)
        self.assertFalse(any("hle_title_production_selftest" in line for line in first), first)
        self.assertEqual(self.build("combined", extra=runner), [], "thread and generic need no new link")
        configured = (*runner, "HLE_TITLE_CONFIG=fixture-a")
        first = self.build("combined", extra=configured)
        self.assertEqual([line for line in first if line.startswith("link ")],
                         [f"link {(self.tmp / 'combined').as_posix()}/hle_title_production_selftest_fixture-a.exe"])
        self.assertEqual(self.build("combined", extra=configured), [], "unchanged configured objects and link")

    # Windows runs `<exe>.cmd` (any PATHEXT suffix) in place of `<exe>`: a recipe line that names the
    # executable without a shell resolves the name the way cmd.exe does, so a record file beside the
    # executable with such a suffix is run instead of it. That failed the hosted Windows job (#4200).
    RUNNABLE_SUFFIXES = frozenset(
        {".com", ".exe", ".bat", ".cmd", ".vbs", ".vbe", ".js", ".jse", ".wsf", ".wsh", ".msc", ".py", ".pyw"}
    )

    def test_no_file_beside_the_executable_can_be_run_in_its_place(self) -> None:
        self.build("sibling")
        names = sorted(path.name for path in (self.tmp / "sibling").glob("hle_thread_selftest.exe.*"))
        self.assertTrue(names, "the link must leave its records beside the executable")
        runnable = [name for name in names if Path(name).suffix.lower() in self.RUNNABLE_SUFFIXES]
        self.assertEqual(runnable, [], "a file with an executable suffix beside the executable shadows it on Windows")

    def test_no_make_file_names_a_record_with_an_executable_suffix(self) -> None:
        pattern = re.compile(r"\$\((?:\w+)\)\.(?:com|bat|cmd|vbs|vbe|jse?|wsf|wsh|msc)\b", re.IGNORECASE)
        found = [
            f"{path.name}:{number}"
            for path in sorted((ROOT / "mk").glob("*.mk"))
            for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1)
            if pattern.search(line)
        ]
        self.assertEqual(found, [], "a record named <variable>.cmd shadows the executable <variable> on Windows")

    # Every target that runs a selftest executable this scheme links, with the files it needs to run, and
    # the build folder its executable lands in (relative to the build root) and the stale name to seed there.
    TARGETS = (
        ("hle-thread-selftest", (), "hle_thread_selftest.exe", ("standin-ran",)),
        ("hle-title-selftest-one", (), "hle_thread_selftest.exe", ("standin-ran --title-config",)),
        ("hle-title-selftest-one", ("HLE_TITLE_CONFIG=fixture-a", "HLE_TITLE_MANIFEST=assets/titles/pspdev-phase5.json"),
         "hle_title_production_selftest_fixture-a.exe", ("standin-ran --title-config",)),
        ("aot-return-boundary-thread-selftest", (), "hle_thread_selftest.exe",
         ("standin-ran --aot-return-boundary", "standin-ran --resume-describe")),
        ("hle-thread-compact-selftest", (), "lite-compact/ci/hle_thread_selftest.exe",
         ("standin-ran", "standin-ran --compact-partition-bounds", "standin-ran --compact-exit-dump")),
    )

    @staticmethod
    def _decoys(tree: Path, exe: str) -> dict[Path, bytes]:
        """Create the files a cleanup by pattern would take beside the executable of one target, and return each
        with its bytes: the runnable suffixes (what an earlier scheme left, and ordinary text that happens to carry
        one), a raw ``.d`` with linker chatter, a temporary of the same prefix, a same-prefix and a same-suffix
        name, names with glob characters (``*`` itself where the file system allows it) and a folder."""
        folder = tree / Path(exe).parent
        name = Path(exe).name
        names = [f"{name}{suffix}" for suffix in
                 (".cmd", ".bat", ".vbs", ".js", ".d", ".d.tmp", ".link-deps.old", "2", ".[x]", ".{a,b}")]
        names += [f"{Path(exe).stem}.cmd", "other.exe.cmd", "notes.js"]
        if os.name != "nt":
            names += [f"{name}.*", f"{name}*", "*"]
        made: dict[Path, bytes] = {}
        for number, entry in enumerate(names):
            data = b"/usr/bin/ld: x.o: note: left by an earlier scheme\n .text 0x1\n" if entry.endswith(".d") \
                else f"@echo decoy {number}, not the executable\r\n".encode()
            (folder / entry).write_bytes(data)
            made[folder / entry] = data
        inner = folder / f"{name}.bat.d"
        inner.mkdir(exist_ok=True)
        (inner / "inner.txt").write_bytes(b"kept\n")
        made[inner / "inner.txt"] = b"kept\n"
        return made

    def _run_every_target(self, name: str, path: str | None, links: bool = False) -> None:
        """Run each target of ``TARGETS`` twice in a build folder that already holds files a cleanup might take
        beside the executable (``_decoys``, and with *links* a symbolic link to a file elsewhere); both runs must
        succeed and print the stand-in's output, and every decoy must be there, unchanged, after each run: the
        recipes delete nothing they did not write."""
        if self.standin is None:
            raise unittest.SkipTest("no gcc to build a stand-in executable")
        for index, (target, assignments, exe, expected) in enumerate(self.TARGETS):
            with self.subTest(target=target, assignments=assignments):
                tree = self.tmp / f"{name}{index}"
                (tree / Path(exe).parent).mkdir(parents=True, exist_ok=True)
                log = self.tmp / f"{name}{index}.log"
                log.write_text("", encoding="utf-8")
                env = {**os.environ, "NK_STUB_LOG": str(log), "NK_STUB_HEADER": self.header.as_posix(),
                       "NK_STUB_EXE": str(self.standin)}
                if path is not None:
                    env["PATH"] = path
                try:
                    root = Path(os.path.relpath(tree, ROOT)).as_posix()
                except ValueError:
                    root = tree.as_posix()   # another volume than the checkout: the build folder is named absolutely
                python = Path(sys.executable).as_posix() if " " not in sys.executable else "python"
                command = [self.make, "--no-print-directory", f"BUILD_ROOT={root}", f"BUILD_DIR={root}",
                           f"CC={python} {(self.tmp / 'cc_a.py').as_posix()}", "GAME_NAME=ci", target, *assignments]
                decoys = self._decoys(tree, exe)
                link = tree / Path(exe).parent / f"{Path(exe).name}.lnk"
                outside = self.tmp / f"outside{index}.txt"
                if links:
                    outside.write_text("outside\n", encoding="utf-8")
                    try:
                        link.symlink_to(outside)
                    except (OSError, NotImplementedError) as error:
                        raise unittest.SkipTest(f"this account may not create symbolic links here: {error}") from None
                for run in (1, 2):
                    done = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, env=env, timeout=600)
                    self.assertEqual(done.returncode, 0, f"run {run}: {done.stdout}{done.stderr}")
                    ran = [line for line in done.stdout.splitlines() if line.startswith("standin-ran")]
                    self.assertEqual(ran, list(expected),
                                     f"run {run}: the executable's own output is the proof of every mode that ran, in order")
                    gone = [str(entry.relative_to(tree)) for entry, data in decoys.items()
                            if not entry.is_file() or entry.read_bytes() != data]
                    self.assertEqual(gone, [], f"run {run}: a file the recipes did not write was deleted or changed")
                    if links:
                        self.assertTrue(link.is_symlink(), f"run {run}: the symbolic link was deleted")
                        self.assertEqual(outside.read_text(encoding="utf-8"), "outside\n")

    def test_every_selftest_target_runs_and_leaves_every_neighbour_in_place(self) -> None:
        self._run_every_target("stale", None)

    def test_a_symbolic_link_beside_the_executable_survives_every_target(self) -> None:
        self._run_every_target("links", None, links=True)

    def test_every_selftest_target_runs_when_make_has_no_sh(self) -> None:
        """The hosted Windows job's shape: no sh on PATH, forward-slash relative executables in the recipes."""
        if os.name != "nt":
            raise unittest.SkipTest("only Windows resolves a recipe's program name without a shell this way")
        system = Path(os.environ["SystemRoot"]) / "System32"
        path = os.pathsep.join(
            dict.fromkeys(
                [str(Path(self.make).parent), str(Path(sys.executable).parent), str(system), str(system.parent)]
            )
        )
        if shutil.which("sh", path=path):
            raise unittest.SkipTest("make's own folder carries a sh, so there is no shell-less run to test")
        self._run_every_target("nosh", path)

    def test_the_executable_runs_from_a_checkout_whose_path_has_a_space(self) -> None:
        """The build's own ``nk_run`` (the helper lines taken from ``mk/build_common.mk``), run by real make from a
        directory with a space in its name with a build folder inside it: the recipe must start the executable (the
        absolute path would be split at the space), with a ``.cmd`` decoy beside it, with and without sh on Windows."""
        if self.standin is None:
            raise unittest.SkipTest("no gcc to build a stand-in executable")
        text = (ROOT / "mk" / "build_common.mk").read_text(encoding="utf-8")
        helpers = [line for line in text.splitlines() if line.startswith(("nk_empty :=", "nk_space :=", "nk_run ="))]
        self.assertEqual(len(helpers), 3)
        folder = self.tmp / "a checkout with space"
        (folder / "build").mkdir(parents=True, exist_ok=True)
        shutil.copy(self.standin, folder / "build" / "x.exe")
        (folder / "build" / "x.exe.cmd").write_text("@echo not the executable\r\n", encoding="utf-8")
        (folder / "Makefile").write_text(
            "\n".join([f"PYTHON = {Path(sys.executable).as_posix()}", *helpers, "run:","\t$(call nk_run,build/x.exe) one", "\t$(call nk_run,build/x.exe)", "fail:", "\t$(call nk_run,build/x.exe) fail", ""]),
            encoding="utf-8",
        )
        paths: list[str | None] = [None]
        if os.name == "nt":
            system = Path(os.environ["SystemRoot"]) / "System32"
            no_sh = os.pathsep.join(dict.fromkeys(
                [str(Path(self.make).parent), str(system), str(system.parent)]))
            if not shutil.which("sh", path=no_sh):
                paths.append(no_sh)
        for path in paths:
            with self.subTest(path="inherited" if path is None else "no sh"):
                env = {**os.environ, **({} if path is None else {"PATH": path})}
                done = subprocess.run([self.make, "-s", "-C", str(folder), "run"], capture_output=True, text=True,
                                      env=env, timeout=120)
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                self.assertEqual([line for line in done.stdout.splitlines() if line.startswith("standin-ran")],
                                 ["standin-ran one", "standin-ran"])
                failed = subprocess.run([self.make, "-s", "-C", str(folder), "fail"], capture_output=True, text=True,
                                        env=env, timeout=120)
                self.assertNotEqual(failed.returncode, 0, failed.stdout + failed.stderr)
                self.assertIn("standin-ran fail", failed.stdout)
                self.assertRegex(failed.stderr, r"\bError 7\b")

    def test_a_linker_map_on_stdout_does_not_break_a_real_link(self) -> None:
        """Linker stdout is independent of the real object dependencies (#4200)."""
        gcc = shutil.which("gcc")
        if gcc is None:
            raise unittest.SkipTest("TOOLCHAIN_MISSING: gcc not on PATH")
        folder = self.tmp / "realmap"
        folder.mkdir(exist_ok=True)
        (folder / "a.h").write_text("#define A 1\n", encoding="utf-8")
        source = folder / "a.c"
        source.write_text('#include "a.h"\nint main(void) { return A - 1; }\n', encoding="utf-8")
        command = [
            self.make, "--no-print-directory", f"BUILD_ROOT={folder.as_posix()}",
            f"BUILD_DIR={folder.as_posix()}", "CC=gcc", "GAME_NAME=ci",
            f"HLE_THREAD_SELFTEST_INPUTS={source.as_posix()}", "LDFLAGS=-Wl,-M", "LIBS=",
            "hle-thread-selftest-build",
        ]
        first = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=300)
        self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
        self.assertIn("Linker script and memory map", first.stdout)
        listed = (folder / "selftest-obj/hle_thread_selftest/abs/a.d").read_text(encoding="utf-8")
        self.assertIn("a.h", listed)
        self.assertNotIn("Linker script and memory map", listed)
        second = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=300)
        self.assertEqual(second.returncode, 0, second.stdout + second.stderr)
        self.assertNotIn("Linker script and memory map", second.stdout, "the unchanged executable was relinked")



if __name__ == "__main__":
    unittest.main()
