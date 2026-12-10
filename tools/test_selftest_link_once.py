# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The production-HLE selftest is linked once per set of inputs, never from stale ones (#4094).

``mk/selftests.mk`` makes ``hle_thread_selftest.exe`` a file target that is linked again when a file
it compiled changed, or when the command line differs from the one recorded after its last link.
These cases run the real ``hle-thread-selftest-build`` rule with a stand-in compiler that records
every invocation, so no 81k-line harness is compiled: they count links and prove that each input
that must force one does (a flag, the compiler, a header the link read), and that an unchanged
second run links nothing. A case that reused the old executable after such a change would fail.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import textwrap
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import scratch_dir  # noqa: E402

#: The stand-in compiler. It writes the file named by ``-o``; a compile (``-c``) with a dependency
#: file writes that file; a link that asks for its dependencies on stdout (``-MF -``) prints one rule
#: for its output naming the extra header the test names in NK_STUB_HEADER (only the link reads it:
#: a header newer than the executable must relink it through the link's own dependency file, not
#: through an object that was compiled again). Every call is logged.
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
    if "-MF" in args:
        target = args[args.index("-MT") + 1]
        dep = args[args.index("-MF") + 1]
        if dep == "-":
            sys.stdout.write(target + ": " + os.environ.get("NK_STUB_HEADER", "") + "\\n")
        else:
            # A compile of a prerequisite object does not read the link-only header.
            with open(dep, "w", encoding="utf-8") as handle:
                handle.write(target + ":\\n")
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

    @classmethod
    def setUpClass(cls) -> None:
        cls.make = make_tool()
        cls.scratch = scratch_dir.TemporaryDirectory(prefix="nakagawa_link_once_")
        cls.tmp = Path(cls.scratch.name)
        for name in ("cc_a.py", "cc_b.py"):
            (cls.tmp / name).write_text(STUB, encoding="utf-8")
        cls.header = cls.tmp / "extra.h"
        cls.header.write_text("// a header the link read\n", encoding="utf-8")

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
        python = sys.executable if " " not in sys.executable else "python"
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

    def test_a_newer_header_the_link_read_links_again(self) -> None:
        self.assertEqual(len(self.links(self.build("header"))), 1)
        self.assertEqual(self.build("header"), [])
        newer = time.time() + 60  # later than the executable, whatever the builds' own times
        os.utime(self.header, (newer, newer))
        try:
            again = self.links(self.build("header"))
        finally:
            earlier = time.time() - 60
            os.utime(self.header, (earlier, earlier))
        self.assertEqual(len(again), 1, "a header newer than the executable must relink it")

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
        for leftover in (self.tmp / "record").glob("hle_thread_selftest.exe.cmd"):
            leftover.unlink()
        self.assertEqual(len(self.links(self.build("record"))), 1, "no recorded command: link again")

    def test_a_dry_run_records_nothing(self) -> None:
        self.build("dry", extra=("-n",))
        self.assertEqual(list((self.tmp / "dry").glob("hle_thread_selftest.exe*")), [])
        self.assertEqual(len(self.links(self.build("dry"))), 1, "a dry run before must not make the real link look done")


if __name__ == "__main__":
    unittest.main()
