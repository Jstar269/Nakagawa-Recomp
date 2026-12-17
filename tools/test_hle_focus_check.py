#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for tools/hle_focus_check.py (issue #307), on small compiled objects."""

from __future__ import annotations

import contextlib
import io
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from typing import Any
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import hle_focus_check  # noqa: E402

CC = shutil.which("gcc") or shutil.which("cc")
NM = shutil.which("nm")
SOURCES = ["fake/focus_a.c", "fake/focus_b.c", "fake/focus_c.c"]


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: needs a C compiler")
@unittest.skipUnless(NM, "needs nm")
class FocusCheckTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)

    def compile(self, name: str, body: str) -> Path:
        source = self.dir / f"{name}.c"
        source.write_text(body, encoding="utf-8")
        obj = self.dir / f"{name}.o"
        subprocess.run([str(CC), "-c", str(source), "-o", str(obj)], check=True)
        return obj

    def link(self, *objects: Path) -> Path:
        exe = self.dir / "t.exe"
        subprocess.run([str(CC), "-o", str(exe), *map(str, objects)], check=True)
        return exe

    def build(self) -> tuple[Path, Path, Path, Path]:
        a = self.compile("focus_a", "int a_only(void) { return 1; }\nint shared(void) { return 2; }\n")
        b = self.compile("focus_b", "int b_only(void) { return 3; }\n")
        c = self.compile("focus_c", "int c_only(void) { return 4; }\n")
        main = self.compile("main", "extern int a_only(void);\nint main(void) { return a_only() - 1; }\n")
        return a, b, c, main

    def run_check(self, exe: Path, include: list[str], required: list[str] | None = None) -> list[str]:
        problems: list[str] = hle_focus_check.check(exe, self.dir, include, [], required or [], NM, SOURCES)
        return problems

    def test_focused_executable_passes(self) -> None:
        a, _, _, main = self.build()
        self.assertEqual(self.run_check(self.link(main, a), ["fake/focus_a.c"], ["a_only"]), [])

    def test_linked_excluded_file_is_reported(self) -> None:
        a, b, _, main = self.build()
        problems = self.run_check(self.link(main, a, b), ["fake/focus_a.c"])
        self.assertEqual(len(problems), 1)
        self.assertIn("focus_b.c is linked", problems[0])
        self.assertIn("b_only", problems[0])

    def test_stub_redefining_included_symbol_is_reported(self) -> None:
        a, _, _, main = self.build()
        stub = self.compile("stub", "int shared(void) { return 9; }\n")
        problems = hle_focus_check.check(self.link(main, a), self.dir, ["fake/focus_a.c"], [stub], [], NM, SOURCES)
        self.assertEqual(len(problems), 1)
        self.assertIn("stub stub.o redefines", problems[0])
        self.assertIn("shared", problems[0])

    def test_missing_required_symbol_is_reported(self) -> None:
        a, _, _, main = self.build()
        problems = self.run_check(self.link(main, a), ["fake/focus_a.c"], ["not_there"])
        self.assertEqual(problems, ["required symbol not_there is not defined in t.exe"])

    def test_missing_excluded_object_fails_closed(self) -> None:
        a, b, _, main = self.build()
        exe = self.link(main, a)
        b.unlink()
        with self.assertRaises(hle_focus_check.FocusError):
            self.run_check(exe, ["fake/focus_a.c"])

    def test_unknown_included_file_fails_closed(self) -> None:
        a, _, _, main = self.build()
        with self.assertRaises(hle_focus_check.FocusError):
            self.run_check(self.link(main, a), ["fake/focus_zzz.c"])


SYNTHETIC_NM_SAMPLE = "\n".join(
    [
        "",
        "   ",
        "file.o:",
        "0000000000000000 T global_func",
        "0000000000000010 t local_func",
        "0000000000000020 D global_data",
        "0000000000000024 d local_data",
        "                 U undef_func",
        "0000000000000030 W weak_defined",
        "0000000000000038 V weak_obj",
        "                 w weak_undef",
        "                 A no_addr_sym",
        "0000000000000040 R .refptr.imported_var",
        "0000000000000048 T .refptr.imported_fn",
        "0000000000000050 T ver_fn@VER_1",
        "0000000000000058 T default_ver_fn@@GLIBC_2.14",
        "0000000000000060 0000000000000010 T four_field_sym",
        "0000000000000070 TT multi_char_type",
    ]
) + "\n"


class NmParsingPinTests(unittest.TestCase):
    """Pin hle_focus_check.defined_symbols output on synthetic nm samples."""

    def _run_with_sample(self, *, local_too: bool, text_only: bool) -> tuple[list[str], set[str]]:
        captured: list[list[str]] = []

        def fake_run(cmd: list[str], **_kwargs: object) -> subprocess.CompletedProcess[str]:
            captured.append(list(cmd))
            return subprocess.CompletedProcess(cmd, 0, stdout=SYNTHETIC_NM_SAMPLE, stderr="")

        with mock.patch("subprocess.run", side_effect=fake_run):
            symbols = hle_focus_check.defined_symbols(
                Path("file.o"), "fake-nm", local_too=local_too, text_only=text_only
            )
        return captured[0], symbols

    def test_defined_symbols_all_types_pins_current_behavior(self) -> None:
        cmd, symbols = self._run_with_sample(local_too=False, text_only=False)
        self.assertEqual(cmd, ["fake-nm", "-g", "--defined-only", "file.o"])
        self.assertEqual(
            symbols,
            {
                "global_func",
                "local_func",
                "global_data",
                "local_data",
                "weak_defined",
                "weak_obj",
                "ver_fn@VER_1",
                "default_ver_fn@@GLIBC_2.14",
                "multi_char_type",
            },
        )

    def test_defined_symbols_text_only_pins_current_behavior(self) -> None:
        cmd, symbols = self._run_with_sample(local_too=True, text_only=True)
        self.assertEqual(cmd, ["fake-nm", "--defined-only", "file.o"])
        self.assertEqual(
            symbols,
            {
                "global_func",
                "local_func",
                "ver_fn@VER_1",
                "default_ver_fn@@GLIBC_2.14",
            },
        )

    def test_defined_symbols_errors_raise_focus_error(self) -> None:
        fail = subprocess.CompletedProcess(["fake-nm"], 1, stdout="", stderr="bad object")
        with mock.patch("subprocess.run", return_value=fail):
            with self.assertRaises(hle_focus_check.FocusError):
                hle_focus_check.defined_symbols(Path("file.o"), "fake-nm")
        with mock.patch("subprocess.run", side_effect=OSError("no such binary")):
            with self.assertRaises(hle_focus_check.FocusError):
                hle_focus_check.defined_symbols(Path("file.o"), "fake-nm")


class SharedNmParserTests(unittest.TestCase):
    """Unit tests for the shared nm parser (F-5f35396b)."""

    def test_parse_nm_defined_symbols_refptr_and_version(self) -> None:
        canned = "\n".join(
            [
                "file.o:",
                "",
                "0000000000000000 T foo",
                "0000000000000008 t bar",
                "0000000000000010 D baz",
                "0000000000000018 R .refptr.hidden_import",
                "0000000000000020 T sym@VER_1",
                "0000000000000028 T sym2@@VER_2",
                "0000000000000030 0000000000000004 T sized_sym",
                "                 U undef_sym",
            ]
        )
        self.assertEqual(
            hle_focus_check.parse_nm_defined_symbols(canned),
            {"foo", "bar", "baz", "sym@VER_1", "sym2@@VER_2"},
        )
        self.assertEqual(
            hle_focus_check.parse_nm_defined_symbols(canned, text_only=True),
            {"foo", "bar", "sym@VER_1", "sym2@@VER_2"},
        )
        self.assertEqual(
            hle_focus_check.parse_nm_defined_symbols(canned, strip_version=True, strict_columns=False),
            {"foo", "bar", "baz", "sym", "sym2", "sized_sym"},
        )

    def test_nm_defined_symbols_raises_on_nonzero_exit(self) -> None:
        fail = subprocess.CompletedProcess(["fake-nm"], 2, stdout="", stderr="invalid format")
        with mock.patch("subprocess.run", return_value=fail):
            with self.assertRaisesRegex(RuntimeError, "failed"):
                hle_focus_check.nm_defined_symbols(Path("bad.o"), "fake-nm")

    def test_non_strict_requires_one_character_type_code(self) -> None:
        """hle_move_proof relies on a multi-character token not being taken for a type code."""
        canned = "\n".join(
            [
                "0000000000000000 TT not_a_type",
                "0000000000000008 0000000000000004 T sized_fn",
                "0000000000000010 0000000000000004 D sized_data",
            ]
        )
        self.assertEqual(
            hle_focus_check.parse_nm_defined_symbols(canned, strict_columns=False),
            {"sized_fn", "sized_data"},
        )
        self.assertEqual(
            hle_focus_check.parse_nm_defined_symbols(canned, strict_columns=False, text_only=True),
            {"sized_fn"},
        )

    def test_refptr_skip_is_an_exact_prefix(self) -> None:
        """Only the MinGW import pseudo-symbols are dropped; a real symbol that merely resembles one stays."""
        canned = "\n".join(
            [
                "0000000000000000 T .refptr.import",
                "0000000000000008 T .refptrlike",
                "0000000000000010 T has.refptr.inside",
            ]
        )
        self.assertEqual(
            hle_focus_check.parse_nm_defined_symbols(canned),
            {".refptrlike", "has.refptr.inside"},
        )
        self.assertEqual(
            hle_focus_check.parse_nm_defined_symbols(canned, strict_columns=False),
            {".refptrlike", "has.refptr.inside"},
        )


class NmRunTests(unittest.TestCase):
    """nm_defined_symbols: the command it runs, how it runs it, and how it reports failure."""

    def _run(self, **kwargs: bool) -> tuple[list[str], dict[str, object], set[str]]:
        captured: list[tuple[list[str], dict[str, object]]] = []

        def fake_run(cmd: list[str], **options: object) -> subprocess.CompletedProcess[str]:
            captured.append((list(cmd), options))
            return subprocess.CompletedProcess(cmd, 0, stdout="0000 T fn@V1\n0008 D data\n0010 0004 T sized\n", stderr="")

        with mock.patch("subprocess.run", side_effect=fake_run):
            symbols = hle_focus_check.nm_defined_symbols(Path("x.o"), "fake-nm", **kwargs)
        return captured[0][0], captured[0][1], symbols

    def test_dynamic_flag_adds_dash_d_after_defined_only(self) -> None:
        """A shared object's exports are only visible with -D, and the global-only -g stays unless local_too."""
        self.assertEqual(self._run(dynamic=True)[0], ["fake-nm", "-g", "--defined-only", "-D", "x.o"])
        self.assertEqual(self._run(dynamic=True, local_too=True)[0], ["fake-nm", "--defined-only", "-D", "x.o"])
        self.assertEqual(self._run()[0], ["fake-nm", "-g", "--defined-only", "x.o"])

    def test_nm_is_run_with_decoding_that_cannot_raise(self) -> None:
        """A non-UTF-8 byte in nm output must not abort the check, and a nonzero exit is reported by us."""
        _, options, _ = self._run()
        self.assertIs(options["capture_output"], True)
        self.assertIs(options["text"], True)
        self.assertEqual(options["encoding"], "utf-8")
        self.assertEqual(options["errors"], "replace")
        self.assertIs(options["check"], False)

    def test_parser_options_reach_the_parser(self) -> None:
        """text_only, strip_version and strict_columns must change what the caller gets back."""
        self.assertEqual(self._run()[2], {"fn@V1", "data"})
        self.assertEqual(self._run(text_only=True)[2], {"fn@V1"})
        self.assertEqual(self._run(strip_version=True)[2], {"fn", "data"})
        self.assertEqual(self._run(strict_columns=False)[2], {"fn@V1", "data", "sized"})

    def test_failure_message_names_command_exit_and_stderr_tail(self) -> None:
        """The error must say what ran and why, keeping the end of a long stderr, not the start."""
        stderr = "HEAD" + "x" * 3000 + "TAIL"
        fail = subprocess.CompletedProcess(["fake-nm"], 3, stdout="", stderr=stderr)
        with mock.patch("subprocess.run", return_value=fail):
            with self.assertRaises(RuntimeError) as caught:
                hle_focus_check.nm_defined_symbols(Path("bad.o"), "fake-nm")
        message = str(caught.exception)
        self.assertIn("fake-nm -g --defined-only bad.o failed (exit 3)", message)
        self.assertTrue(message.endswith("TAIL"))
        self.assertNotIn("HEAD", message)
        self.assertEqual(len(message.split("\n", 1)[1]), 2000)

    def test_defined_symbols_failure_messages(self) -> None:
        """A missing nm and a failing nm must each be reported in words that identify the cause."""
        with mock.patch("subprocess.run", side_effect=OSError("no such binary")):
            with self.assertRaisesRegex(hle_focus_check.FocusError, "cannot run fake-nm: no such binary"):
                hle_focus_check.defined_symbols(Path("file.o"), "fake-nm")
        fail = subprocess.CompletedProcess(["fake-nm"], 1, stdout="", stderr="bad object")
        with mock.patch("subprocess.run", return_value=fail):
            with self.assertRaisesRegex(hle_focus_check.FocusError, "failed .exit 1.:\nbad object"):
                hle_focus_check.defined_symbols(Path("file.o"), "fake-nm")


def sym(name: str, kind: str = "T", is_global: bool = True) -> tuple[str, str, bool]:
    return (name, kind, is_global)


class FocusCheckLogicTests(unittest.TestCase):
    """check() on a modelled symbol table, so the decision logic is pinned without a toolchain."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)
        self.exe = self.dir / "t.exe"
        self.tables: dict[Path, list[tuple[str, str, bool]]] = {}

    def add(self, stem: str, *entries: tuple[str, str, bool], on_disk: bool = True) -> Path:
        path = self.dir / f"{stem}.o"
        if on_disk:
            path.write_bytes(b"")
        self.tables[path] = list(entries)
        return path

    def set_exe(self, *entries: tuple[str, str, bool]) -> None:
        self.tables[self.exe] = list(entries)

    def fake_nm(
        self, path: Path, nm: str, local_too: bool = False, text_only: bool = False
    ) -> set[str]:
        self.assertEqual(nm, "fake-nm")
        return {
            name
            for name, kind, is_global in self.tables[Path(path)]
            if (is_global or local_too) and (not text_only or kind in ("T", "t"))
        }

    def check(
        self,
        included: list[str],
        stubs: list[Path] | None = None,
        required: list[str] | None = None,
        sources: list[str] | None = SOURCES,
    ) -> list[str]:
        with mock.patch.object(hle_focus_check, "defined_symbols", side_effect=self.fake_nm):
            problems: list[str] = hle_focus_check.check(
                self.exe, self.dir, included, stubs or [], required or [], "fake-nm", sources
            )
        return problems

    def three_files(self) -> None:
        self.add("focus_a", sym("a_only"))
        self.add("focus_b", sym("b_only"))
        self.add("focus_c", sym("c_only"))

    def test_hidden_local_text_symbol_of_excluded_file_is_a_leak(self) -> None:
        """A linked ELF executable keeps HLE symbols as locals; reading only globals would miss the leak."""
        self.three_files()
        self.set_exe(sym("a_only"), sym("b_only", "t", False))
        problems = self.check(["fake/focus_a.c"])
        self.assertEqual(len(problems), 1)
        self.assertIn("focus_b.c is linked: b_only", problems[0])

    def test_executable_data_symbol_is_not_a_linked_function(self) -> None:
        """Data names collide with unrelated runtime statics, so only functions count as linked."""
        self.add("focus_a", sym("a_only"))
        self.add("focus_b", sym("b_data", "T"), sym("b_table", "D"))
        self.add("focus_c", sym("c_only"))
        self.set_exe(sym("a_only"), sym("b_data", "D"), sym("b_table", "D"))
        self.assertEqual(self.check(["fake/focus_a.c"]), [])

    def test_excluded_data_symbol_is_not_a_leak(self) -> None:
        """Only an excluded file's functions are compared; a data name equal to a runtime function is not a leak."""
        self.add("focus_a", sym("a_only"))
        self.add("focus_b", sym("shared_name", "D"))
        self.add("focus_c", sym("c_only"))
        self.set_exe(sym("a_only"), sym("shared_name"))
        self.assertEqual(self.check(["fake/focus_a.c"]), [])

    def test_excluded_static_function_is_not_a_leak(self) -> None:
        """An excluded file's static helper is not its API; the same name in the runtime is not a leak."""
        self.add("focus_a", sym("a_only"))
        self.add("focus_b", sym("b_only"), sym("helper", "t", False))
        self.add("focus_c", sym("c_only"))
        self.set_exe(sym("a_only"), sym("helper"))
        self.assertEqual(self.check(["fake/focus_a.c"]), [])

    def test_included_static_of_an_excluded_global_name_is_allowed(self) -> None:
        """An included file's own static helper may share a name with an excluded file's global."""
        self.add("focus_a", sym("a_only"), sym("helper", "t", False))
        self.add("focus_b", sym("helper"))
        self.add("focus_c", sym("c_only"))
        self.set_exe(sym("a_only"), sym("helper", "t", False))
        self.assertEqual(self.check(["fake/focus_a.c"]), [])

    def test_every_included_file_contributes_allowed_symbols(self) -> None:
        """With two included files, the first one's symbols stay allowed."""
        self.add("focus_a", sym("a_only"), sym("helper_a", "t", False))
        self.add("focus_b", sym("helper_a"), sym("helper_c"))
        self.add("focus_c", sym("c_only"), sym("helper_c", "t", False))
        self.set_exe(sym("a_only"), sym("c_only"), sym("helper_a", "t", False), sym("helper_c", "t", False))
        self.assertEqual(self.check(["fake/focus_a.c", "fake/focus_c.c"]), [])

    def test_stub_symbols_are_allowed_and_every_stub_counts(self) -> None:
        """A stub stands in for an excluded file's functions, global or static, and so does a second stub."""
        self.three_files()
        self.add("focus_b", sym("b_only"), sym("b_two"), sym("b_three"))
        stub1 = self.add("stub1", sym("b_only"), sym("b_two", "t", False))
        stub2 = self.add("stub2", sym("b_three"))
        self.set_exe(sym("a_only"), sym("b_only"), sym("b_two", "t", False), sym("b_three"))
        self.assertEqual(self.check(["fake/focus_a.c"], [stub1, stub2]), [])

    def test_stub_shadow_ignores_static_symbols_on_either_side(self) -> None:
        """Only a stub global against an included global is a second definition."""
        self.three_files()
        self.add("focus_a", sym("a_only"), sym("static_a", "t", False), sym("global_a"))
        stub = self.add("stub", sym("static_a"), sym("global_a", "t", False))
        self.set_exe(sym("a_only"))
        self.assertEqual(self.check(["fake/focus_a.c"], [stub]), [])

    def test_stub_shadow_checks_every_included_file_and_every_stub(self) -> None:
        """Globals of all included files count, and each offending stub gets its own report."""
        self.three_files()
        stub1 = self.add("stub1", sym("a_only"))
        stub2 = self.add("stub2", sym("c_only"))
        stub3 = self.add("stub3", sym("fine"))
        self.set_exe(sym("a_only"), sym("c_only"))
        problems = self.check(["fake/focus_a.c", "fake/focus_c.c"], [stub1, stub2, stub3])
        self.assertEqual(
            problems,
            [
                "stub stub1.o redefines symbols of a linked HLE file: a_only",
                "stub stub2.o redefines symbols of a linked HLE file: c_only",
            ],
        )

    def test_stub_shadow_lists_six_sorted_names(self) -> None:
        """The report stays readable: six names, in sorted order."""
        self.three_files()
        names = [f"g{index}" for index in range(8, 0, -1)]
        self.add("focus_a", *[sym(name) for name in names])
        stub = self.add("stub", *[sym(name) for name in names])
        self.set_exe(sym("g1"))
        self.assertEqual(
            self.check(["fake/focus_a.c"], [stub]),
            ["stub stub.o redefines symbols of a linked HLE file: g1, g2, g3, g4, g5, g6"],
        )

    def test_leak_report_truncates_after_six_and_counts_the_rest(self) -> None:
        """Six leaks list in full; seven or eight say how many more there are."""
        self.add("focus_a", sym("a_only"))
        self.add("focus_c", sym("c_only"))
        for count, expected in (
            (6, "fake/focus_b.c is linked: f1, f2, f3, f4, f5, f6"),
            (7, "fake/focus_b.c is linked: f1, f2, f3, f4, f5, f6 and 1 more"),
            (8, "fake/focus_b.c is linked: f1, f2, f3, f4, f5, f6 and 2 more"),
        ):
            names = [f"f{index}" for index in range(count, 0, -1)]
            self.add("focus_b", *[sym(name) for name in names])
            self.set_exe(sym("a_only"), *[sym(name) for name in names])
            self.assertEqual(self.check(["fake/focus_a.c"]), [expected])

    def test_each_excluded_file_is_reported_in_name_order_before_required(self) -> None:
        """Stub problems come first, then each leaking file by name with its source path, then missing symbols."""
        self.three_files()
        stub = self.add("stub", sym("a_only"))
        self.set_exe(sym("a_only"), sym("b_only"), sym("c_only"))
        problems = self.check(["fake/focus_a.c"], [stub], ["missing_one", "a_only", "missing_two"])
        self.assertEqual(
            problems,
            [
                "stub stub.o redefines symbols of a linked HLE file: a_only",
                "fake/focus_b.c is linked: b_only",
                "fake/focus_c.c is linked: c_only",
                "required symbol missing_one is not defined in t.exe",
                "required symbol missing_two is not defined in t.exe",
            ],
        )

    def test_required_symbol_must_be_a_linked_function(self) -> None:
        """A data symbol of the right name does not show the subsystem is present."""
        self.three_files()
        self.set_exe(sym("a_only"), sym("a_data", "D"), sym("a_hidden", "t", False))
        problems = self.check(["fake/focus_a.c"], required=["a_only", "a_hidden", "a_data"])
        self.assertEqual(problems, ["required symbol a_data is not defined in t.exe"])

    def test_included_file_is_matched_by_name_whatever_its_directory(self) -> None:
        """The Makefile may name an included source with a different prefix than the source list."""
        self.three_files()
        self.set_exe(sym("a_only"), sym("b_only"))
        problems = self.check(["elsewhere/dir/focus_a.c"])
        self.assertEqual(problems, ["fake/focus_b.c is linked: b_only"])

    def test_unknown_included_files_are_all_named_sorted(self) -> None:
        """The refusal names every unknown file, so one run fixes the whole command line."""
        self.three_files()
        with self.assertRaises(hle_focus_check.FocusError) as caught:
            self.check(["fake/focus_a.c", "x/zz.c", "x/aa.c"])
        self.assertEqual(str(caught.exception), "not HLE files listed by tools/hle_sources.py: aa, zz")

    def test_no_included_file_fails_closed(self) -> None:
        """Naming no HLE file would make every file excluded and the check meaningless."""
        self.three_files()
        self.set_exe(sym("a_only"))
        with self.assertRaisesRegex(hle_focus_check.FocusError, "no included HLE file named"):
            self.check([])

    def test_missing_excluded_object_message_names_file_and_path(self) -> None:
        """The failure says which source has no object and where it was looked for."""
        self.add("focus_a", sym("a_only"))
        self.add("focus_b", sym("b_only"), on_disk=False)
        self.add("focus_c", sym("c_only"))
        self.set_exe(sym("a_only"))
        with self.assertRaises(hle_focus_check.FocusError) as caught:
            self.check(["fake/focus_a.c"])
        self.assertEqual(
            str(caught.exception),
            f"no object for the excluded file fake/focus_b.c at {self.dir / 'focus_b.o'}",
        )

    def test_missing_object_is_checked_for_a_directory_too(self) -> None:
        """An object path that is not a regular file counts as missing."""
        self.add("focus_a", sym("a_only"))
        self.add("focus_b", sym("b_only"), on_disk=False)
        (self.dir / "focus_b.o").mkdir()
        self.add("focus_c", sym("c_only"))
        self.set_exe(sym("a_only"))
        with self.assertRaises(hle_focus_check.FocusError):
            self.check(["fake/focus_a.c"])

    def test_default_sources_are_the_runtime_hle_sources(self) -> None:
        """Without an explicit list, the project's own HLE source list defines what is excluded."""
        self.add("focus_a", sym("a_only"))
        self.add("focus_b", sym("b_only"))
        self.set_exe(sym("a_only"), sym("b_only"))
        with mock.patch.object(hle_focus_check.hle_sources, "RUNTIME_HLE_SOURCES", ["p/focus_a.c", "p/focus_b.c"]):
            problems = self.check(["focus_a.c"], sources=None)
        self.assertEqual(problems, ["p/focus_b.c is linked: b_only"])


class MainTests(unittest.TestCase):
    """The command line: exit codes, what goes to which stream, and what check() is handed."""

    def run_main(self, argv: list[str], **check_result: Any) -> tuple[int, str, str, mock.MagicMock]:
        out = io.StringIO()
        err = io.StringIO()
        with (
            mock.patch.object(hle_focus_check, "check", **check_result) as fake_check,
            mock.patch.object(hle_focus_check.hle_sources, "RUNTIME_HLE_SOURCES", ["a.c", "b.c", "c.c", "d.c"]),
            contextlib.redirect_stdout(out),
            contextlib.redirect_stderr(err),
        ):
            code = hle_focus_check.main(argv)
        return code, out.getvalue(), err.getvalue(), fake_check

    def test_success_prints_counts_on_stdout_and_returns_zero(self) -> None:
        """CI logs show how many HLE files the focused build links and how many are absent."""
        code, out, err, _ = self.run_main(
            ["--exe", "dir/t.exe", "--objdir", "o", "--include", "a.c", "b.c"], return_value=[]
        )
        self.assertEqual(code, 0)
        self.assertEqual(out, "hle_focus_check: t.exe links 2 of 4 HLE files; the other 2 are absent\n")
        self.assertEqual(err, "")

    def test_problems_go_to_stderr_with_exit_one(self) -> None:
        """Every problem is printed, none is dropped, and a failing check prints no success line."""
        code, out, err, _ = self.run_main(
            ["--exe", "t.exe", "--objdir", "o", "--include", "a.c"], return_value=["first", "second"]
        )
        self.assertEqual(code, 1)
        self.assertEqual(out, "")
        self.assertEqual(err, "hle_focus_check: FAIL: first\nhle_focus_check: FAIL: second\n")

    def test_focus_error_is_incomplete_with_exit_one(self) -> None:
        """A check that could not be made is reported as INCOMPLETE, never as a pass."""
        code, out, err, _ = self.run_main(
            ["--exe", "t.exe", "--objdir", "o", "--include", "a.c"],
            side_effect=hle_focus_check.FocusError("no object"),
        )
        self.assertEqual(code, 1)
        self.assertEqual(out, "")
        self.assertEqual(err, "hle_focus_check: INCOMPLETE: no object\n")

    def test_arguments_reach_check(self) -> None:
        """Each option must arrive at check() in its own slot, with paths as Path objects."""
        argv = [
            "--exe", "t.exe", "--objdir", "obj", "--include", "a.c", "b.c",
            "--stub", "s1.o", "s2.o", "--require", "sym1", "sym2", "--nm", "my-nm",
        ]
        _, _, _, fake_check = self.run_main(argv, return_value=[])
        fake_check.assert_called_once_with(
            Path("t.exe"), Path("obj"), ["a.c", "b.c"], [Path("s1.o"), Path("s2.o")], ["sym1", "sym2"], "my-nm"
        )

    def test_stub_and_require_default_to_empty_and_nm_to_the_path_lookup(self) -> None:
        """Stubs and required symbols are optional; nm falls back to the one on PATH, else the bare name."""
        argv = ["--exe", "t.exe", "--objdir", "obj", "--include", "a.c"]
        with mock.patch("shutil.which", return_value="/tools/nm"):
            _, _, _, fake_check = self.run_main(argv, return_value=[])
        fake_check.assert_called_once_with(Path("t.exe"), Path("obj"), ["a.c"], [], [], "/tools/nm")
        with mock.patch("shutil.which", return_value=None):
            _, _, _, fake_check = self.run_main(argv, return_value=[])
        self.assertEqual(fake_check.call_args.args[-1], "nm")

    def test_exe_objdir_and_include_are_required(self) -> None:
        """Leaving out any of the three mandatory options is a usage error, not a default."""
        full = {"--exe": ["t.exe"], "--objdir": ["o"], "--include": ["a.c"]}
        for omitted in full:
            argv = [token for option, values in full.items() if option != omitted for token in (option, *values)]
            with self.subTest(omitted=omitted), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as caught:
                    hle_focus_check.main(argv)
                self.assertEqual(caught.exception.code, 2)
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            hle_focus_check.main(["--exe", "t.exe", "--objdir", "o", "--include"])


if __name__ == "__main__":
    unittest.main()
