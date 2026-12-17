# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for the relocatable compilation database tool (issue #368)."""

from __future__ import annotations

import contextlib
import io
import json
import os
from pathlib import Path
import sys
import tempfile
from typing import Any
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import compdb_relocate  # noqa: E402

OLD = "/old/checkout"
BS = chr(92)


def _entry() -> dict:
    return {
        "directory": OLD,
        "file": OLD + "/src/rt/a.c",
        "arguments": ["gcc", "-I" + OLD + "/src", "-c", OLD + "/src/rt/a.c",
                      "-o", OLD + "/build/a.o", "-I/usr/include"],
    }


class RelocateTests(unittest.TestCase):
    def test_paths_under_root_become_relative(self) -> None:
        (out,) = compdb_relocate.relocate([_entry()], OLD, "/new/place")
        self.assertEqual(out["directory"], "/new/place")
        self.assertEqual(out["file"], "src/rt/a.c")
        self.assertEqual(out["arguments"], ["gcc", "-Isrc", "-c", "src/rt/a.c",
                                            "-o", "build/a.o", "-I/usr/include"])

    def test_no_old_root_survives_anywhere(self) -> None:
        (out,) = compdb_relocate.relocate([_entry()], OLD, "/new/place")
        self.assertNotIn(OLD, json.dumps(out))

    def test_backslash_roots_and_command_strings(self) -> None:
        root = "C:" + BS + "w" + BS + "nk"
        entry = {"directory": root, "file": root + BS + "x.c",
                 "command": "gcc -IC:/w/nk/src -c C:/w/nk/x.c"}
        (out,) = compdb_relocate.relocate([entry], root, "D:/moved")
        self.assertEqual(out["file"], "x.c")
        self.assertEqual(out["command"], "gcc -Isrc -c x.c")

    def test_sibling_prefix_is_not_rewritten(self) -> None:
        entry = {"directory": OLD, "file": OLD + "-other/x.c", "arguments": []}
        (out,) = compdb_relocate.relocate([entry], OLD, "/n")
        self.assertEqual(out["file"], OLD + "-other/x.c")

    def test_glued_and_quoted_path_options_leave_no_checkout_path(self) -> None:
        entry = {"directory": OLD, "file": OLD + "/a.c",
                 "arguments": ["gcc", "-isystem" + OLD + "/inc", "-iquote" + OLD + "/q", "--sysroot=" + OLD + "/s",
                               "-MF" + OLD + "/build/a.d", "-isystem/usr/include", "--sysroot=/opt/sdk"]}
        (out,) = compdb_relocate.relocate([entry], OLD, "/n")
        self.assertEqual(out["arguments"], ["gcc", "-isysteminc", "-iquoteq", "--sysroot=s", "-MFbuild/a.d",
                                            "-isystem/usr/include", "--sysroot=/opt/sdk"])
        spaced = {"directory": "C:/a b", "file": "C:/a b/x.c",
                  "command": 'gcc  -I"C:/a b/src" -isystemC:/a/inc "C:/a b/sub dir/x.c" -o "C:/a b/x.o"'}
        (out,) = compdb_relocate.relocate([spaced], "C:/a b", "D:/m")
        self.assertEqual(out["command"], 'gcc  -Isrc -isystemC:/a/inc "sub dir/x.c" -o x.o')
        self.assertNotIn("C:/a b", json.dumps(out))

    def test_a_root_that_is_no_checkout_folder_is_refused(self) -> None:
        # With no directory (or --old-root /) every absolute path used to lose its leading slash.
        with tempfile.TemporaryDirectory() as tmp:
            db = Path(tmp) / "compile_commands.json"
            original = json.dumps([{"file": "/usr/include/x.h", "arguments": ["-I/usr/include"]}])
            db.write_text(original, encoding="utf-8")
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(compdb_relocate.main([str(db), "--root", tmp]), 1)
                self.assertEqual(compdb_relocate.main([str(db), "--old-root", "/", "--root", tmp]), 1)
            self.assertEqual(db.read_text(encoding="utf-8"), original)
        for root in ("", "/", "C:/", "C:" + BS):
            with self.subTest(root=root), self.assertRaisesRegex(ValueError, "COMPDB_ROOT_INVALID"):
                compdb_relocate.relocate([_entry()], root, "/n")

    def test_each_entry_keeps_its_own_folder_under_the_new_root(self) -> None:
        entries = [{"directory": OLD + "/build", "file": "../src/a.c", "arguments": ["gcc", "-I../src", "-c", "../src/a.c"]},
                   {"directory": OLD, "file": OLD + "/src/b.c", "arguments": ["gcc", "-c", OLD + "/src/b.c"]},
                   {"directory": "/elsewhere", "file": "c.c", "arguments": []}]
        first, second, third = compdb_relocate.relocate(entries, OLD, "/new")
        self.assertEqual((first["directory"], first["file"]), ("/new/build", "../src/a.c"))
        self.assertEqual((second["directory"], second["file"]), ("/new", "src/b.c"))
        self.assertEqual(third["directory"], "/elsewhere")
        # The default old root is the folder every entry is in, not the first entry's folder.
        self.assertEqual(compdb_relocate.default_old_root(entries[:2]), OLD)
        with tempfile.TemporaryDirectory() as tmp:
            db = Path(tmp) / "compile_commands.json"
            db.write_text(json.dumps(entries[:2]), encoding="utf-8")
            self.assertEqual(compdb_relocate.main([str(db), "--root", tmp]), 0)
            first, second = json.loads(db.read_text(encoding="utf-8"))
            self.assertEqual(first["directory"], Path(tmp).resolve().as_posix() + "/build")
            self.assertEqual(second["file"], "src/b.c")

    def test_main_rewrites_file_in_place(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            db = Path(tmp) / "compile_commands.json"
            db.write_text(json.dumps([_entry()]), encoding="utf-8")
            self.assertEqual(compdb_relocate.main([str(db), "--root", tmp]), 0)
            (out,) = json.loads(db.read_text(encoding="utf-8"))
            self.assertEqual(out["directory"], Path(tmp).resolve().as_posix())
            self.assertEqual(out["file"], "src/rt/a.c")

    def test_additional_glued_and_assignment_flags_are_relocated(self) -> None:
        """Compilers glue checkout paths to -include, -isysroot, -MT/-MQ, and -name= flags."""
        entry = {
            "directory": OLD,
            "file": OLD + "/a.c",
            "arguments": [
                "gcc",
                "-include" + OLD + "/cfg.h",
                "-isysroot" + OLD + "/sdk",
                "-MT" + OLD + "/build/a.o",
                "-MQ" + OLD + "/build/a.o",
                "-DFOO=" + OLD + "/data",
                "-fmacro-prefix-map=" + OLD + "/src",
            ],
        }
        (out,) = compdb_relocate.relocate([entry], OLD, "/n")
        self.assertEqual(
            out["arguments"],
            [
                "gcc",
                "-includecfg.h",
                "-isysrootsdk",
                "-MTbuild/a.o",
                "-MQbuild/a.o",
                "-DFOO=data",
                "-fmacro-prefix-map=src",
            ],
        )

    def test_exact_root_path_becomes_dot_standalone_and_glued(self) -> None:
        """An argument equal to the checkout root (standalone or glued) must become '.'."""
        entry = {
            "directory": OLD,
            "file": OLD + "/a.c",
            "arguments": ["gcc", "-I" + OLD, OLD],
        }
        (out,) = compdb_relocate.relocate([entry], OLD, "/n")
        self.assertEqual(out["arguments"], ["gcc", "-I.", "."])

    def test_trailing_root_separators_keep_the_option_operand(self) -> None:
        sibling = OLD + "-other/"
        entry = {
            "directory": OLD,
            "arguments": ["gcc", "-I" + OLD + "/", "-c", "a.c", "-isystem", OLD + BS,
                          "--sysroot=" + OLD + "//", "-I" + OLD + "/inc/", "-I" + sibling, sibling],
        }
        (out,) = compdb_relocate.relocate([entry], OLD, "/n")
        self.assertEqual(out["arguments"], ["gcc", "-I.", "-c", "a.c", "-isystem", ".",
                                            "--sysroot=.", "-Iinc/", "-I" + sibling, sibling])

    def test_quoted_root_with_trailing_slash_in_command(self) -> None:
        entry = {"directory": OLD, "command": f'gcc -I"{OLD}/" -isystem "{OLD}/" -c a.c'}
        (out,) = compdb_relocate.relocate([entry], OLD, "/n")
        self.assertEqual(out["command"], "gcc -I. -isystem . -c a.c")

    def test_non_flag_substring_and_unrelated_backslash_paths_stay_untouched(self) -> None:
        """Paths that contain the old root after a non-flag prefix or live outside it stay verbatim."""
        external_inc = "-I" + "D:" + BS + "sdk" + BS + "inc"
        entry = {
            "directory": OLD,
            "file": "/mnt" + OLD + "/a.c",
            "arguments": ["gcc", "prefix" + OLD + "/a.c", external_inc],
        }
        (out,) = compdb_relocate.relocate([entry], OLD, "/n")
        self.assertEqual(out["file"], "/mnt" + OLD + "/a.c")
        self.assertEqual(out["arguments"], ["gcc", "prefix" + OLD + "/a.c", external_inc])

    def test_command_single_quotes_and_unchanged_quoted_words_are_preserved(self) -> None:
        """Single-quoted checkout paths in command strings relocate while unrelated quoted words keep quotes."""
        entry = {
            "directory": "C:/a b",
            "file": "C:/a b/x.c",
            "command": "gcc '-IC:/a b/src' 'C:/a b/sub dir/x.c' '-DMSG=keep me' \"/other/path\"",
        }
        (out,) = compdb_relocate.relocate([entry], "C:/a b", "D:/m")
        self.assertEqual(
            out["command"],
            "gcc -Isrc \"sub dir/x.c\" '-DMSG=keep me' \"/other/path\"",
        )

    def test_lowercase_drive_root_is_refused(self) -> None:
        """Windows drive roots are case-insensitive and must be refused in lowercase too."""
        for root in ("c:/", "c:" + BS, "c:"):
            with self.subTest(root=root), self.assertRaisesRegex(
                compdb_relocate.RelocateError, "COMPDB_ROOT_INVALID"
            ):
                compdb_relocate.relocate([_entry()], root, "/n")

    def test_directory_trailing_slash_sibling_and_external_backslashes(self) -> None:
        """Directories under the old root ignore trailing slashes; sibling and external ones stay verbatim."""
        external_dir = "D:" + BS + "elsewhere"
        entries = [
            {"directory": OLD + "/", "file": OLD + "/a.c"},
            {"directory": OLD + "/build/", "file": "../a.c"},
            {"directory": OLD + "-other", "file": "b.c"},
            {"directory": external_dir, "file": "c.c"},
        ]
        reanchored_root, reanchored_sub, sibling, external = compdb_relocate.relocate(entries, OLD, "/new")
        self.assertEqual(reanchored_root["directory"], "/new")
        self.assertEqual(reanchored_sub["directory"], "/new/build")
        self.assertEqual(sibling["directory"], OLD + "-other")
        self.assertEqual(external["directory"], external_dir)

    def test_default_old_root_handles_trailing_slashes_backslashes_invalid_entries_and_siblings(self) -> None:
        """default_old_root normalises slashes, skips invalid entries, and stops at component boundaries."""
        self.assertEqual(compdb_relocate.default_old_root([{"directory": OLD + "/"}]), OLD)
        win_entries = [
            {"directory": "C:" + BS + "w" + BS + "nk" + BS + "a"},
            {"directory": "C:" + BS + "w" + BS + "nk" + BS + "b"},
        ]
        self.assertEqual(compdb_relocate.default_old_root(win_entries), "C:/w/nk")
        self.assertEqual(
            compdb_relocate.default_old_root([{"directory": ""}, {"directory": OLD + "/src"}]),
            OLD + "/src",
        )
        mixed: list[Any] = ["not-a-dict", {"directory": OLD + "/src"}]
        self.assertEqual(compdb_relocate.default_old_root(mixed), OLD + "/src")
        self.assertEqual(
            compdb_relocate.default_old_root([{"directory": OLD + "/a"}, {"directory": OLD + "/b"}]),
            OLD,
        )
        self.assertEqual(
            compdb_relocate.default_old_root([{"directory": OLD}, {"directory": OLD + "-other"}]),
            "/old",
        )

    def test_relocate_normalises_new_root_and_handles_optional_fields(self) -> None:
        """relocate normalises new_root, defaults missing directory, allows missing file, and relocates output."""
        entries = [
            {"directory": OLD + "/build", "output": OLD + "/build/a.o"},
            {"file": OLD + "/src/a.c"},
        ]
        first, second = compdb_relocate.relocate(entries, OLD, "D:" + BS + "moved" + BS)
        self.assertEqual(first["directory"], "D:/moved/build")
        self.assertEqual(first["output"], "build/a.o")
        self.assertNotIn("file", first)
        self.assertEqual(second["directory"], "D:/moved")
        self.assertEqual(second["file"], "src/a.c")

    def test_main_cli_defaults_old_root_override_errors_and_trailing_newline(self) -> None:
        """main defaults --root to cwd, honours --old-root, reports errors to stderr, and ends output with newline."""
        with tempfile.TemporaryDirectory() as tmp:
            db = Path(tmp) / "compile_commands.json"
            db.write_text(json.dumps([_entry()]), encoding="utf-8")
            previous_cwd = os.getcwd()
            try:
                os.chdir(tmp)
                self.assertEqual(compdb_relocate.main([str(db)]), 0)
            finally:
                os.chdir(previous_cwd)
            raw = db.read_text(encoding="utf-8")
            self.assertTrue(raw.endswith("\n"))
            (out,) = json.loads(raw)
            self.assertEqual(out["directory"], Path(tmp).resolve().as_posix())

            subdir_entry = {"directory": OLD + "/build", "file": OLD + "/src/a.c"}
            db.write_text(json.dumps([subdir_entry]), encoding="utf-8")
            self.assertEqual(compdb_relocate.main([str(db), "--old-root", OLD, "--root", tmp]), 0)
            (out,) = json.loads(db.read_text(encoding="utf-8"))
            self.assertEqual(out["directory"], Path(tmp).resolve().as_posix() + "/build")
            self.assertEqual(out["file"], "src/a.c")

            not_a_list = '{"not": "a list"}'
            db.write_text(not_a_list, encoding="utf-8")
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                self.assertEqual(compdb_relocate.main([str(db), "--root", tmp]), 1)
            self.assertIn("not a JSON list", err.getvalue())
            self.assertEqual(db.read_text(encoding="utf-8"), not_a_list)

            db.write_text(json.dumps([_entry()]), encoding="utf-8")
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                self.assertEqual(compdb_relocate.main([str(db), "--old-root", "/", "--root", tmp]), 1)
            self.assertIn("COMPDB_ROOT_INVALID", err.getvalue())


if __name__ == "__main__":
    unittest.main()
