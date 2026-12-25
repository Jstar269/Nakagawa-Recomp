# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""A guest module's import stubs get their bodies by its import table (#6071).

One retail toolchain gives each imported library a stub section of its own
(.sceStub.text.<library>). Only a section named exactly .sceStub.text counted as a guest
module's import code, so such a module lost every import, and its first call stopped the game.
The module's own import table decides now, for a runtime-placed module, a fixed-address one,
and one translated at a fixed base; a stub that can get no body is named by the build. The
executable already took its stubs from the table. All images are synthetic
(tools/import_fixtures.build_per_library_module_elf); no game bytes are involved.
"""

from __future__ import annotations

import contextlib
import io
import re
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import analyze
import codegen
import import_fixtures
import import_stub_census as census

LIBS = [("SynthCtrl", [0x11000001, 0x11000002]), ("SynthSysMem", [0x22000001])]
FIXED_LINK = 0x08B00000
MODULE_BASE = 0x08C00000
#: Each way a build translates a guest module: (label, relocatable, link address, --extra-elf
#: suffix, the load base its generated names carry).
ROUTES = (
    ("runtime-placed", True, 0, "@runtime", 0),
    ("runtime-placed, fixed address", False, FIXED_LINK, "@runtime", 0),
    ("translated at a fixed base", True, 0, f"@{MODULE_BASE:x}", MODULE_BASE),
)


class ModuleStubSections(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory(prefix="codegen_stub_sections_")
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)
        self.main = self.root / "main.elf"
        self.main.write_bytes(import_fixtures.build_text_stub_run_elf(2)[0])
        self.runs = 0

    def translate(self, data, suffix, main=None):
        """(status, every generated C file's text, stderr) of a build with one guest module."""
        self.runs += 1
        out = self.root / f"out{self.runs}" / "g_recomp.c"
        out.parent.mkdir()
        module = self.root / "synth.prx"
        module.write_bytes(data)
        arguments = ["codegen.py", str(main or self.main), str(out)]
        if suffix is not None:
            arguments.append(f"--extra-elf={module}{suffix}")
        stderr = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
            status = codegen.main(arguments)
        generated = "\n".join(path.read_text(encoding="ascii")
                              for path in sorted(out.parent.glob("*.c")))
        return status, generated, stderr.getvalue()

    @staticmethod
    def prefix(data, suffix):
        return f"l{codegen.fnv1a64(data):016x}" if suffix == "@runtime" else "f"

    def body(self, generated, name):
        match = re.search(rf"(?ms)^void {name}\(CpuState \*s\) \{{.*?^\}}", generated)
        return match.group(0) if match else None

    def assert_imports_translated(self, route, **options):
        _label, relocatable, link, suffix, base = route
        data, stubs, lie = import_fixtures.build_per_library_module_elf(
            LIBS, base_vaddr=link, relocatable=relocatable, **options)
        status, generated, err = self.translate(data, suffix)
        self.assertEqual(status, 0, err)
        prefix = self.prefix(data, suffix)
        for address, (library, nid) in stubs.items():
            body = self.body(generated, f"{prefix}_{base + address:08x}")
            self.assertIsNotNone(body, f"{library} 0x{nid:08x} at 0x{address:08x} has no body")
            self.assertIn(f"import: {library} nid 0x{nid:08x}", body)
            self.assertIn(f"sr_syscall(s, 0x{nid:08x}u);", body, "the import reaches the HLE")
        # module_start calls the first import of each library, straight into its body.
        start = self.body(generated, f"{prefix}_{base + link:08x}")
        self.assertIsNotNone(start)
        first = {}
        for address, (library, _nid) in sorted(stubs.items()):
            first.setdefault(library, address)
        for address in first.values():
            self.assertIn(f"{prefix}_{base + address:08x}(s);", start)
        self.assertNotIn("IMPORT_STUB_WITHOUT_BODY", err)
        return generated, err, prefix, base, lie

    def test_every_library_section_of_a_module_keeps_its_imports(self):
        # Failing before: neither import had a body and both calls dispatched to
        # target-not-executable.
        for route in ROUTES:
            with self.subTest(route=route[0]):
                self.assert_imports_translated(route)

    def test_a_stub_section_the_file_names_or_flags_as_data_is_still_the_tables(self):
        for route in ROUTES:
            for options in ({"stubs_in": ".data.stubs"}, {"stub_section_flags": 2},
                            {"stubs_in": ".odd", "stub_section_flags": 6}):
                with self.subTest(route=route[0], **options):
                    self.assert_imports_translated(route, **options)

    def test_words_of_a_stub_section_marked_as_data_get_no_interpreter_authority(self):
        # They get their bodies from the table alone. The interpreter still may not run them.
        for flags, held in ((6, True), (2, False)):
            with self.subTest(flags=flags):
                data, stubs, _lie = import_fixtures.build_per_library_module_elf(
                    LIBS, stub_section_flags=flags)
                module = codegen.translate_runtime_module(0, None, data=data, name="synth.prx")
                for address in stubs:
                    self.assertEqual(analyze.in_ranges(address, module.spans), held)
                    self.assertIn(address, dict(module.functions))

    def test_a_section_name_that_lies_makes_no_import_and_no_code(self):
        for route in ROUTES:
            with self.subTest(route=route[0]):
                generated, _err, prefix, base, lie = self.assert_imports_translated(
                    route, lying_section=".sceStub.text.x")
                self.assertIsNone(self.body(generated, f"{prefix}_{base + lie[0]:08x}"))
        data, _stubs, lie = import_fixtures.build_per_library_module_elf(
            LIBS, lying_section=".sceStub.text.x")
        module = codegen.translate_runtime_module(0, None, data=data, name="synth.prx")
        self.assertFalse(any(analyze.in_ranges(word, module.spans)
                             for word in range(lie[0], lie[1], 4)))

    def test_a_stub_the_module_does_not_map_stops_the_build_by_name(self):
        # The analyzer refuses the table and names the entry; nothing is written.
        for (label, relocatable, link, suffix, base) in ROUTES:
            for stray in (0x00200000, 0x00000022):
                with self.subTest(route=label, stray=hex(stray)):
                    data, _stubs, _lie = import_fixtures.build_per_library_module_elf(
                        LIBS, base_vaddr=link, relocatable=relocatable,
                        stray_window=("SynthStray", 0x33000001, link + stray))
                    status, generated, err = self.translate(data, suffix)
                    self.assertEqual(status, 1, err)
                    self.assertEqual(generated, "")
                    self.assertRegex(err, r"ANALYZER_IMPORT_TABLE_INVALID: .*import entry at .* "
                                          rf"function stub span at 0x{base + link + stray:08x}")

    def test_a_stub_no_body_can_stand_for_is_named_and_the_others_keep_theirs(self):
        # Mapped, but past the module's file bytes: memory the loader clears. A fixed-address
        # file maps its file bytes alone, so there the analyzer refuses the table by name.
        stray = 0x1000
        for (label, relocatable, link, suffix, base) in ROUTES:
            with self.subTest(route=label):
                data, stubs, _lie = import_fixtures.build_per_library_module_elf(
                    LIBS, base_vaddr=link, relocatable=relocatable, bss_size=0x2000,
                    stray_window=("SynthStray", 0x33000001, link + stray))
                status, generated, err = self.translate(data, suffix)
                if not relocatable:
                    self.assertEqual(status, 1, err)
                    self.assertIn(f"function stub span at 0x{link + stray:08x}", err)
                    continue
                self.assertEqual(status, 0, err)
                lines = [line for line in err.splitlines() if "IMPORT_STUB_WITHOUT_BODY" in line]
                self.assertEqual(len(lines), 1, err)
                self.assertIn(f"synth.prx@0x{base + link + stray:08x} SynthStray 0x33000001: "
                              "it lies outside the module's file bytes", lines[0])
                for address in stubs:
                    named = self.body(generated, f"{self.prefix(data, suffix)}_{base + address:08x}")
                    self.assertEqual(named is None, address == link + stray)

    def test_the_executable_names_a_stub_that_gets_no_body(self):
        # Its entries are the analysis's, as before: a stub in a section that is no code has
        # none, which only the census said.
        data, stubs, _lie = import_fixtures.build_per_library_module_elf(
            LIBS, base_vaddr=FIXED_LINK, relocatable=False, stub_section_flags=2)
        main = self.root / "data_stubs.elf"
        main.write_bytes(data)
        status, generated, err = self.translate(b"", None, main=main)
        self.assertEqual(status, 0, err)
        for address, (library, nid) in stubs.items():
            self.assertIn(f"IMPORT_STUB_WITHOUT_BODY: executable@0x{address:08x} {library} "
                          f"0x{nid:08x}: it lies in no executable range", err)
        self.assertNotIn("sr_syscall(s, 0x22000001u);", generated)
        data, _stubs, _lie = import_fixtures.build_per_library_module_elf(
            LIBS, base_vaddr=FIXED_LINK, relocatable=False)
        main.write_bytes(data)
        status, generated, err = self.translate(b"", None, main=main)
        self.assertEqual(status, 0, err)
        self.assertNotIn("IMPORT_STUB_WITHOUT_BODY", err)
        self.assertIn("sr_syscall(s, 0x22000001u);", generated)

    def test_one_stub_section_changes_nothing(self):
        # Neither the ranges nor the entries of such a module are touched, so its output is the
        # one it always had.
        for (label, relocatable, link, _suffix, base) in ROUTES:
            with self.subTest(route=label):
                data, stubs, _lie = import_fixtures.build_per_library_module_elf(
                    LIBS, base_vaddr=link, relocatable=relocatable, single_section=True)
                elf = analyze.Elf(data, base=base if relocatable else None)
                ranges = analyze.exec_ranges(elf)
                table = {base + address: stubs[address] for address in stubs}
                self.assertEqual(analyze.import_stub_placement(elf, table, ranges), ([], [], []))
                same, extra = codegen.module_stub_ranges(elf, table, ranges, "synth.prx")
                self.assertIs(same, ranges)
                self.assertEqual(extra, [])

    def test_the_census_agrees_with_the_translation(self):
        for options, missing in (({}, 0), ({"stubs_in": ".data.stubs"}, 0),
                                 ({"stray_window": ("SynthStray", 0x33000001, 0x1000),
                                   "bss_size": 0x2000}, 1)):
            with self.subTest(**options):
                data, stubs, _lie = import_fixtures.build_per_library_module_elf(LIBS, **options)
                path = self.root / "census.prx"
                path.write_bytes(data)
                record = census.census_image(str(path), 0, label="census.prx")
                self.assertEqual(record["stubs"], len(stubs))
                named = {row["addr"] for row in record["missing"] + record["runtime_missing"]}
                self.assertEqual(len(named), missing, record)


if __name__ == "__main__":
    unittest.main()
