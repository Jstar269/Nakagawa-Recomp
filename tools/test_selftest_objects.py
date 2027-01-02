# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The production-HLE selftests compile one object per source and never link a stale one (#4169).

``mk/selftests.mk`` compiles each source of ``hle-thread-selftest-build`` and
``hle-title-selftest-one`` to its own object and keeps it between builds. These cases run the
real rules with a stand-in compiler that logs every call, so nothing native is compiled: an
unchanged second build compiles nothing, and each input that must recompile an object does so
(a header the compile read, a define, another compiler, the same compiler at another version,
a harness copy older than the objects, another title configuration). A rule that reused an
object after such a change would fail here.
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

import hle_sources  # noqa: E402
import makefile_text  # noqa: E402
import scratch_dir  # noqa: E402

#: The runtime HLE source whose stand-in compile reads the test's header, named through
#: tools/hle_sources.py like every other reader of the HLE sources (#307).
HEADER_READER = Path(hle_sources.RUNTIME_HLE_SOURCES[0])

#: The stand-in compiler. ``--version`` prints NK_STUB_VERSION. A call with ``-o`` writes that file
#: and logs ``compile <output> <defines>`` (with ``-c``) or ``link <output>``; a compile with ``-MF``
#: writes a dependency rule naming its source, plus NK_STUB_HEADER for the source NK_STUB_HEADER_FOR.
STUB = textwrap.dedent(
    """\
    import os, sys
    args = sys.argv[1:]
    if "--version" in args:
        print("stub-cc " + os.environ.get("NK_STUB_VERSION", "1"))
        sys.exit(0)
    if "-o" not in args:
        sys.exit(0)
    out = args[args.index("-o") + 1]
    kind = "compile" if "-c" in args else "link"
    defines = " ".join(a for a in args if a.startswith("-DNK_PROBE"))
    with open(os.environ["NK_STUB_LOG"], "a", encoding="utf-8") as log:
        log.write(kind + " " + out + " " + defines + "\\n")
    with open(out, "w", encoding="utf-8") as handle:
        handle.write("stub")
    if "-MF" in args:
        source = args[args.index("-c") + 1]
        deps = [source]
        if os.path.basename(source) == os.environ.get("NK_STUB_HEADER_FOR"):
            deps.append(os.environ["NK_STUB_HEADER"])
        with open(args[args.index("-MF") + 1], "w", encoding="utf-8") as handle:
            handle.write(args[args.index("-MT") + 1] + ": " + " ".join(deps) + "\\n")
    """
)


def make_tool() -> str:
    make = shutil.which("mingw32-make") or shutil.which("make")
    if make is None:
        raise unittest.SkipTest("no make on this host")
    return make


class SelftestObjectTests(unittest.TestCase):
    scratch: scratch_dir.TemporaryDirectory | None = None
    make: str
    tmp: Path
    header: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls.make = make_tool()
        cls.scratch = scratch_dir.TemporaryDirectory(prefix="nakagawa_selftest_objects_")
        cls.tmp = Path(cls.scratch.name)
        for name in ("cc_a.py", "cc_b.py"):
            (cls.tmp / name).write_text(STUB, encoding="utf-8")
        cls.header = cls.tmp / "read.h"
        cls.header.write_text("// a header one compile read\n", encoding="utf-8")
        past = time.time() - 3600
        os.utime(cls.header, (past, past))

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.scratch is not None:
            cls.scratch.cleanup()
            cls.scratch = None

    def build(self, tree: str, *goals: str, cc: str = "cc_a.py", version: str = "1") -> list[str]:
        """Run make in the build tree ``tree``; the logged compiles and links, in order."""
        build_root = self.tmp / tree
        build_root.mkdir(exist_ok=True)
        log = self.tmp / f"{tree}.log"
        log.write_text("", encoding="utf-8")
        # One job, whatever make this runs under: the log's order is the order of the compiles.
        env = {**os.environ, "MAKEFLAGS": "", "NK_STUB_LOG": str(log), "NK_STUB_VERSION": version,
               "NK_STUB_HEADER": self.header.as_posix(), "NK_STUB_HEADER_FOR": HEADER_READER.name}
        # A path with spaces would split in the recipe, so fall back to the `python` the build itself uses.
        python = Path(sys.executable).as_posix() if " " not in sys.executable else "python"
        result = subprocess.run(
            [self.make, "--no-print-directory", f"BUILD_ROOT={build_root.as_posix()}",
             f"BUILD_DIR={(build_root / 'ci').as_posix()}", f"CC={python} {(self.tmp / cc).as_posix()}",
             "GAME_NAME=ci", *(goals or ("hle-thread-selftest-build",))],
            cwd=ROOT, capture_output=True, text=True, env=env, timeout=600,
        )
        self.assertEqual(result.returncode, 0, result.stdout[-4000:] + result.stderr[-4000:])
        return log.read_text(encoding="utf-8").splitlines()

    @staticmethod
    def compiles(calls: list[str]) -> list[str]:
        """The selftest objects compiled (the runtime's own ge.o has a rule of its own)."""
        return [call.split()[1] for call in calls if call.startswith("compile ") and "/selftest-obj/" in call]

    @staticmethod
    def links(calls: list[str]) -> list[str]:
        return [call for call in calls if call.startswith("link ") and call.split()[1].endswith("hle_thread_selftest.exe")]

    def test_an_unchanged_second_build_compiles_and_links_nothing(self) -> None:
        first = self.build("unchanged")
        self.assertEqual(len(self.compiles(first)), 100, "one compile per selftest source")
        self.assertEqual(len(set(self.compiles(first))), 100, "every source has its own object")
        self.assertEqual(len(self.links(first)), 1)
        response = self.tmp / "unchanged" / "ci" / "selftest-obj" / "hle_thread_selftest" / "link.rsp"
        listed = response.read_text(encoding="utf-8").split()
        self.assertEqual([name for name in listed if name in self.compiles(first)], self.compiles(first),
                         "the link's response file names every compiled object, in compile order")
        second = self.build("unchanged")
        self.assertEqual(self.compiles(second), [], "nothing changed, so nothing compiles")
        self.assertEqual(self.links(second), [], "nothing changed, so nothing links")

    def test_a_newer_header_recompiles_the_object_that_read_it(self) -> None:
        self.build("header")
        newer = time.time() + 60  # later than every object, whatever the builds' own times
        os.utime(self.header, (newer, newer))
        try:
            again = self.compiles(self.build("header"))
        finally:
            past = time.time() - 3600
            os.utime(self.header, (past, past))
        self.assertEqual(len(again), 1, again)
        self.assertTrue(again[0].endswith("/" + HEADER_READER.with_suffix(".o").as_posix()), again)

    def test_a_define_recompiles_every_object_with_it(self) -> None:
        self.build("flag")
        probe = "HLE_THREAD_SELFTEST_FLAGS=-DNK_PROBE_FLAG"
        calls = self.build("flag", "hle-thread-selftest-build", probe)
        compiled = [call for call in calls if call.startswith("compile ") and "/selftest-obj/" in call]
        self.assertEqual(len(compiled), 100, "an object compiled without the define must not be linked")
        self.assertTrue(all(call.endswith("-DNK_PROBE_FLAG") for call in compiled), compiled[:3])
        self.assertEqual(self.compiles(self.build("flag", "hle-thread-selftest-build", probe)), [])
        self.assertEqual(len(self.compiles(self.build("flag"))), 100, "dropping the define recompiles too")

    def test_another_compiler_recompiles_every_object(self) -> None:
        self.build("compiler")
        self.assertEqual(len(self.compiles(self.build("compiler", cc="cc_b.py"))), 100)

    def test_the_same_compiler_at_another_version_recompiles_every_object(self) -> None:
        """The runtime profile names the compiler's identity, so an upgrade under one name counts."""
        self.build("version")
        self.assertEqual(len(self.compiles(self.build("version", version="2"))), 100)

    def test_a_harness_copy_older_than_the_objects_is_compiled(self) -> None:
        """The cosim scheduler mutants name harness copies, all written before any lane built.

        Each copy sits in its mutant's own folder under the same name, so every copy maps to one
        object; the second mutant's copy is older than the first one's object.
        """
        copies = []
        for number, age in ((1, 3600), (2, 7200)):
            copy_dir = self.tmp / f"mutant-{number}"
            copy_dir.mkdir(exist_ok=True)
            copy = copy_dir / "hle_thread_selftest.c"
            shutil.copyfile(ROOT / "tests" / "native" / "hle_thread_selftest.c", copy)
            past = time.time() - age
            os.utime(copy, (past, past))
            copies.append(copy)
        for copy in copies:
            compiled = self.compiles(self.build("harness", "hle-thread-selftest-build",
                                                f"HLE_THREAD_SELFTEST_SOURCE={copy.as_posix()}"))
            self.assertIn("/abs/hle_thread_selftest.o", " ".join(compiled),
                          f"{copy.parent.name}'s harness was not compiled")

    def test_a_dry_run_writes_nothing(self) -> None:
        self.build("dry", "-n", "hle-thread-selftest-build")
        self.assertFalse((self.tmp / "dry" / "ci" / "selftest-obj").exists())
        self.assertEqual(len(self.compiles(self.build("dry"))), 100, "a dry run must not make a build look done")

    def test_another_title_configuration_recompiles_the_title_objects(self) -> None:
        build_dir = (self.tmp / "title" / "ci").as_posix()
        harness = f"{build_dir}/selftest-obj/hle-title-probe/tests/native/hle_thread_selftest.o"

        def title(manifest: str) -> list[str]:
            return self.compiles(self.build("title", harness, "HLE_TITLE_CONFIG=probe",
                                            f"HLE_TITLE_MANIFEST={manifest}"))

        self.assertEqual(title("assets/titles/synthetic.json"), [harness])
        self.assertEqual(title("assets/titles/synthetic.json"), [], "the same configuration reuses it")
        self.assertEqual(title("assets/titles/pspdev-phase5.json"), [harness],
                         "a header written for another manifest must recompile the object")


class SelftestObjectRulesReaderTests(unittest.TestCase):
    """tools/makefile_text.py finds what a per-object selftest link links.

    The link reads ``@<folder>/link.rsp`` and names no source, so the wiring tests that check a
    selftest's link (test_build_truth, test_cpu_lle, test_domain_mode, test_nkstate,
    test_native_core_build, test_sched_invariants) resolve it through these rule sets.
    """

    def test_the_live_rule_sets_and_their_links(self) -> None:
        makefile = makefile_text.read_makefile(ROOT)
        rules = makefile_text.selftest_object_rules(makefile)
        self.assertEqual(
            [(rule.folder, rule.flags, rule.inputs) for rule in rules],
            [("$(HLE_THREAD_SELFTEST_OBJ_DIR)", "HLE_THREAD_SELFTEST_CFLAGS", "$(HLE_THREAD_SELFTEST_INPUTS)"),
             ("$(HLE_TITLE_SELFTEST_OBJ_DIR)", "HLE_TITLE_SELFTEST_CFLAGS", "$(HLE_TITLE_SELFTEST_INPUTS)")],
        )
        for rule, prefix in zip(rules, ("HLE_THREAD_SELFTEST", "HLE_TITLE_SELFTEST"), strict=True):
            target = f"{prefix}_LINK ="
            link = makefile.split("\n" + target, 1)[1].split("\n", 1)[0]
            self.assertIn(rule.response_file, link, target)
            self.assertIn(f"$({rule.flags})", link, target)
            self.assertEqual(makefile_text.with_selftest_link_inputs(link, rules), f"{link} {rule.inputs}")

    def test_arguments_keep_their_nesting_and_continuations(self) -> None:
        text = makefile_text.read_makefile(ROOT)
        call = ("$(eval $(call nk_selftest_rules,$(BUILD_DIR)/a,A_FLAGS,$(filter-out x.c,$(A_SRCS))\\\n"
                "\tb.c,$(HDR),,))\n")
        rules = makefile_text.selftest_object_rules(text + "\n" + call)
        self.assertEqual(rules[-1], makefile_text.SelftestObjectRules(
            "$(BUILD_DIR)/a", "A_FLAGS", "$(filter-out x.c,$(A_SRCS)) \tb.c"))
        self.assertEqual(rules[-1].response_file, "@$(BUILD_DIR)/a/link.rsp")

    def test_a_command_without_a_response_file_is_unchanged(self) -> None:
        rules = makefile_text.selftest_object_rules(makefile_text.read_makefile(ROOT))
        command = "\t$(CC) -o $(BUILD_DIR)/x.exe src/rt/guest_interp.c"
        self.assertEqual(makefile_text.with_selftest_link_inputs(command, rules), command)
        self.assertEqual(makefile_text.selftest_object_rules(command), [])

    def test_a_suffixed_response_file_does_not_supply_the_original_inputs(self) -> None:
        rules = makefile_text.selftest_object_rules(makefile_text.read_makefile(ROOT))
        for rule in rules:
            with self.subTest(response_file=rule.response_file):
                command = f"\t$(CC) -o $(BUILD_DIR)/x.exe {rule.response_file}.bak $(LIBS)"
                self.assertEqual(makefile_text.with_selftest_link_inputs(command, rules), command)

    def test_a_changed_rule_shape_stops_the_reader(self) -> None:
        """A define that no longer writes the inputs' objects to link.rsp must not be read as one that does."""
        makefile = makefile_text.read_makefile(ROOT)
        for needle, changed in (
                ("NK_SELFTEST_OBJS = $(call nk_selftest_objs,$(1),$(3))",
                 "NK_SELFTEST_OBJS = $(call nk_selftest_objs,$(1),$(4))"),
                ("(record.parent / 'link.rsp').write_text(os.environ['NK_SELFTEST_OBJS']",
                 "(record.parent / 'objs.rsp').write_text(os.environ['NK_SELFTEST_OBJS']"),
                ("$$(CC) $$($(2)) $$(DEPFLAGS) -c $(source) -o $$@",
                 "$$(CC) $$(CFLAGS) $$(DEPFLAGS) -c $(source) -o $$@")):
            with self.subTest(needle=needle):
                self.assertEqual(makefile.count(needle), 1)
                with self.assertRaisesRegex(ValueError, "changed shape"):
                    makefile_text.selftest_object_rules(makefile.replace(needle, changed))


if __name__ == "__main__":
    unittest.main()
