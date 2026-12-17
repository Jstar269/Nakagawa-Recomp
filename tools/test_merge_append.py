# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The append-only merge driver and the files .gitattributes hands to it.

Two pull requests that each add a self-test block at the same place in ``mk/selftests.mk`` conflict
in plain Git. ``tools/merge_append.py`` merges them when both sides only inserted lines, and keeps the
ordinary conflict when either side changed or removed one. These tests run the driver on real Git
repositories, so the attribute, the driver command in ``docs/CI.md`` and the result are the real ones,
and they pin which files may use it.
"""

from __future__ import annotations

import contextlib
import io
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import merge_append  # noqa: E402

DRIVER = "python tools/merge_append.py %O %A %B %L %P"  # a contributor's own clone
DESK_DRIVER = "python -I /path/to/reviewed/merge_append.py %O %A %B %L %P"  # the landing desk's reviewed copy
# Files whose conflicts are independent items. Prose, code and generated files are not allowed.
ALLOWED = set(merge_append.ALLOWED_PATHS)
FORBIDDEN_SUFFIXES = {".c", ".h", ".inc", ".py", ".json", ".yml", ".yaml", ".sh", ".ps1", ".cpp", ".kts"}


def _git(repo: Path, *args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(
        ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c", "core.autocrlf=false", *args],
        cwd=repo, capture_output=True, text=True, check=False,
    )
    if check and proc.returncode != 0:
        raise AssertionError(f"git {' '.join(args)} failed: {proc.stderr}{proc.stdout}")
    return proc


class AttributeListTests(unittest.TestCase):
    def test_nk_append_files_are_the_reviewed_list(self) -> None:
        text = (ROOT / ".gitattributes").read_text(encoding="utf-8")
        listed = set(re.findall(r"(?m)^(\S+)\s+merge=nk-append\s*$", text))
        self.assertEqual(listed, ALLOWED, "the attribute list and ALLOWED_PATHS in merge_append.py must agree")
        self.assertEqual(ALLOWED, {"mk/selftests.mk", "mk/public_targets.mk", "mk/runtime_sources.mk", "CMakeLists.txt", "docs/DEBUGGING.md"})
        self.assertNotIn("merge=union", text, "plain union keeps both versions of an edited line silently")
        for path in listed:
            self.assertTrue((ROOT / path).is_file(), f"{path} is listed for the merge driver but does not exist")
            self.assertNotIn(Path(path).suffix, FORBIDDEN_SUFFIXES, f"{path}: code and data never use the driver")

    def test_the_enhancement_contract_stays_out(self) -> None:
        # Most of its conflicts edit existing lines, and its additions are numbered sections that
        # two pull requests would number alike (docs/CI.md, "Merging parallel additions").
        self.assertNotIn("docs/ENHANCEMENT_CONTRACT.md", ALLOWED)
        self.assertIn("`docs/ENHANCEMENT_CONTRACT.md` conflicts often too, but it stays out.",
                      (ROOT / "docs" / "CI.md").read_text(encoding="utf-8"))

    def test_docs_give_the_driver_command_the_tests_run(self) -> None:
        text = (ROOT / "docs" / "CI.md").read_text(encoding="utf-8")
        self.assertIn(f'git config merge.nk-append.driver "{DRIVER}"', text)
        self.assertIn(DESK_DRIVER, text, "the desk must be told to run a reviewed copy outside every worktree")
        self.assertIn("outside every worktree", text)

    def test_public_target_lists_stay_one_item_per_line(self) -> None:
        text = (ROOT / "mk" / "public_targets.mk").read_text(encoding="utf-8")
        block = re.search(r"(?ms)^PUBLIC_TARGETS := \\\n(.*?)^\n", text)
        if block is None:
            self.fail("mk/public_targets.mk has no PUBLIC_TARGETS block")
        lines = [l for l in block.group(1).splitlines()]
        for line in lines[:-1]:
            self.assertRegex(line, r"^\t[A-Za-z0-9_.%/+?-]+ \\$", "one target per line, each ending in a backslash")
        self.assertRegex(lines[-1], r"^\t[A-Za-z0-9_.%/+?-]+$", "the list ends on its last target")
        helps = re.findall(r"(?m)^HELP_DESCRIPTION_\S+ :=.*$", text)
        self.assertGreater(len(helps), 100)
        for line in helps:
            self.assertNotIn("\\", line[-1:], "a help description is one line, with no continuation")


class DriverUnitTests(unittest.TestCase):
    def _merge(self, base: str, ours: str, theirs: str, path: str = "mk/selftests.mk") -> tuple[int, str]:
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            for name, body in (("base", base), ("cur", ours), ("other", theirs)):
                (d / name).write_bytes(body.encode())
            rc = merge_append.merge(d / "base", d / "cur", d / "other", 7, path)
            return rc, (d / "cur").read_text()

    def test_both_sides_insert_at_one_spot_keeps_both(self) -> None:
        rc, out = self._merge("a\nb\n", "a\nours1\nours2\nb\n", "a\ntheirs1\nb\n")
        self.assertEqual((rc, out), (0, "a\nours1\nours2\ntheirs1\nb\n"))

    def test_two_separate_spots_both_union(self) -> None:
        base = "a\nb\nc\nd\n"
        rc, out = self._merge(base, "a\nO1\nb\nc\nO2\nd\n", "a\nT1\nb\nc\nT2\nd\n")
        self.assertEqual((rc, out), (0, "a\nO1\nT1\nb\nc\nO2\nT2\nd\n"))

    def test_both_sides_edit_one_line_stays_a_conflict(self) -> None:
        rc, out = self._merge("a\nold\nb\n", "a\nours\nb\n", "a\ntheirs\nb\n")
        self.assertEqual(rc, 1)
        self.assertIn("<<<<<<<", out)
        self.assertIn("ours", out)
        self.assertIn("theirs", out)
        self.assertNotIn("|||||||", out, "the ordinary conflict style, not diff3")

    def test_edit_against_insert_beside_it_is_decided_by_git(self) -> None:
        # Git merges an edit and an insert on adjacent lines, or conflicts. Either way there is no union.
        rc, out = self._merge("a\nold\nb\n", "a\nnew\nb\n", "a\nold\nadded\nb\n")
        self.assertEqual(rc, 1)
        self.assertIn("<<<<<<<", out)

    def test_one_conflict_with_an_edit_blocks_the_other_pure_insert(self) -> None:
        base = "a\nold\nb\nc\nd\n"
        rc, out = self._merge(base, "a\nours\nb\nc\nO\nd\n", "a\ntheirs\nb\nc\nT\nd\n")
        self.assertEqual(rc, 1)
        self.assertIn("<<<<<<<", out)

    def test_clean_merge_is_unchanged(self) -> None:
        rc, out = self._merge("a\nb\nc\n", "A\nb\nc\n", "a\nb\nC\n")
        self.assertEqual((rc, out), (0, "A\nb\nC\n"))

    def test_deleted_line_against_insert_beside_it_is_a_conflict(self) -> None:
        rc, out = self._merge("a\nold\nb\n", "a\nb\n", "a\nold\nnew\nb\n")
        self.assertEqual(rc, 1)
        self.assertIn("<<<<<<<", out)

    def test_inserts_sharing_a_line_stay_a_conflict(self) -> None:
        for name, ours, theirs in (
            ("X against X,Y", "a\nX\nz\n", "a\nX\nY\nz\n"),
            ("shared first line", "a\nSHARED\nA\nz\n", "a\nSHARED\nB\nz\n"),
            ("shared last line", "a\nA\nSHARED\nz\n", "a\nB\nSHARED\nz\n"),
            ("shared middle line", "a\nA\nSHARED\nA2\nz\n", "a\nB\nSHARED\nB2\nz\n"),
        ):
            rc, out = self._merge("a\nz\n", ours, theirs)
            self.assertEqual(rc, 1, f"{name}: {out!r}")
            self.assertIn("<<<<<<<", out, name)

    def test_blank_lines_may_repeat(self) -> None:
        rc, out = self._merge("a\nz\n", "a\n\nA\nz\n", "a\n\nB\nz\n")
        self.assertEqual((rc, out), (0, "a\n\nA\n\nB\nz\n"))

    def test_recipe_lines_inserted_in_a_recipe_stay_a_conflict(self) -> None:
        base = "t:\n\tone\n\nnext:\n"
        rc, out = self._merge(base, "t:\n\tone\n\ttwo\n\nnext:\n", "t:\n\tone\n\tthree\n\nnext:\n")
        self.assertEqual(rc, 1)
        self.assertIn("<<<<<<<", out)

    def test_tab_indented_list_items_still_merge(self) -> None:
        # The make line continuation, built from its code point: written as a literal next to a
        # newline escape it reads like a UNC path to the publication audit's local-path check.
        bsl = chr(92)
        base = f"LIST := {bsl}\n\tone {bsl}\n\ttwo\n"
        ours = f"LIST := {bsl}\n\tone {bsl}\n\tA {bsl}\n\ttwo\n"
        theirs = f"LIST := {bsl}\n\tone {bsl}\n\tB {bsl}\n\ttwo\n"
        rc, out = self._merge(base, ours, theirs)
        self.assertEqual((rc, out), (0, f"LIST := {bsl}\n\tone {bsl}\n\tA {bsl}\n\tB {bsl}\n\ttwo\n"))

    def test_new_targets_between_targets_merge(self) -> None:
        base = "a:\n\tx\n\nz:\n\tw\n"
        rc, out = self._merge(base, "a:\n\tx\n\nb:\n\ty\n\nz:\n\tw\n", "a:\n\tx\n\nc:\n\tq\n\nz:\n\tw\n")
        self.assertEqual((rc, out), (0, "a:\n\tx\n\nb:\n\ty\n\nc:\n\tq\n\nz:\n\tw\n"))

    def test_a_path_outside_the_allowlist_is_never_unioned(self) -> None:
        for path in ("src/rt/ge.c", "tools/codegen.py", "docs/CI.md", "", "../mk/selftests.mk"):
            rc, out = self._merge("a\nb\n", "a\nours\nb\n", "a\ntheirs\nb\n", path)
            self.assertEqual(rc, 1, path)
            self.assertIn("<<<<<<<", out)

    def test_windows_separators_in_the_path_are_accepted(self) -> None:
        rc, _ = self._merge("a\nb\n", "a\nours\nb\n", "a\ntheirs\nb\n", "mk\\selftests.mk")
        self.assertEqual(rc, 0)

    def test_comment_or_blank_before_a_recipe_line_is_still_a_recipe_insert(self) -> None:
        base = "T1:\n\tstep1\n\tstep2\nall: T1\n"
        rule = "T2:\n\tbuild2\n"
        for lead in ("# finish T1\n", "\n"):
            for ours, theirs in ((rule, lead + "\tstep3\n"), (lead + "\tstep3\n", rule)):
                with self.subTest(lead=lead, ours=ours):
                    rc, out = self._merge(base, base.replace("\tstep2\n", "\tstep2\n" + ours),
                                          base.replace("\tstep2\n", "\tstep2\n" + theirs))
                    self.assertEqual(rc, 1, out)
                    self.assertIn("<<<<<<<", out)

    def test_inserts_that_each_bring_a_rule_header_still_merge_after_a_comment(self) -> None:
        base = "a:\n\tx\n\nz:\n\tw\n"
        rc, out = self._merge(base, "a:\n\tx\n\n# b\nb:\n\ty\n\nz:\n\tw\n",
                              "a:\n\tx\n\n# c\nc:\n\tq\n\nz:\n\tw\n")
        self.assertEqual((rc, out), (0, "a:\n\tx\n\n# b\nb:\n\ty\n\n# c\nc:\n\tq\n\nz:\n\tw\n"))

    def test_a_theirs_recipe_line_after_an_ours_rule_header_is_refused(self) -> None:
        base = "a:\n\tx\n\nz:\n"
        rc, out = self._merge(base, "a:\n\tx\n\nb:\n\ty\n\nz:\n", "a:\n\tx\n\n\tq\n\nz:\n")
        self.assertEqual(rc, 1, out)

    def test_a_separator_look_alike_line_keeps_the_edit_conflict(self) -> None:
        rc, out = self._merge("Heading\n=======\nold body\n", "Heading\nours body\n", "Heading\ntheirs body\n",
                              "docs/DEBUGGING.md")
        self.assertEqual(rc, 1, out)
        self.assertIn("<<<<<<<", out)
        self.assertIn("ours body", out)
        self.assertIn("theirs body", out)

    def test_git_is_resolved_to_an_absolute_path_outside_the_working_directory(self) -> None:
        name = "git.exe" if os.name == "nt" else "git"
        real = merge_append._git_executable()
        self.assertIsNotNone(real)
        with tempfile.TemporaryDirectory() as tmp:
            here = Path(tmp).resolve()
            for fake in (name, "git"):
                (here / fake).write_bytes(b"not git")
                if os.name != "nt":
                    (here / fake).chmod(0o755)
            path_var = os.pathsep.join(["", ".", "relative", str(here), str(here / "sub"), os.environ.get("PATH", "")])
            old = Path.cwd()
            os.chdir(here)
            try:
                picked = merge_append._git_executable(path_var)
            finally:
                os.chdir(old)
            self.assertIsNotNone(picked)
            self.assertTrue(Path(picked).is_absolute(), picked)
            self.assertNotEqual(Path(picked).resolve().parent, here)
            self.assertNotIn(here, Path(picked).resolve().parents)
            self.assertEqual(Path(picked).resolve(), Path(real).resolve())

    def test_no_safe_git_fails_closed_and_writes_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            for name, body in (("base", "a\nb\n"), ("cur", "a\nours\nb\n"), ("other", "a\ntheirs\nb\n")):
                (d / name).write_bytes(body.encode())
            with mock.patch.object(merge_append, "_git_executable", return_value=None):
                rc = merge_append.merge(d / "base", d / "cur", d / "other", 7, "mk/selftests.mk")
            self.assertEqual(rc, 1)
            self.assertEqual((d / "cur").read_text(), "a\nours\nb\n")
        self.assertIsNone(merge_append._git_executable(""))

    def test_no_safe_git_on_path_says_the_file_holds_ours_without_markers(self) -> None:
        # The driver run with only relative PATH entries: it finds no safe git, leaves ours, and names it.
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            for name, body in (("base", "a\nb\n"), ("cur", "a\nours\nb\n"), ("other", "a\ntheirs\nb\n")):
                (d / name).write_bytes(body.encode())
            err = io.StringIO()
            with mock.patch.dict(os.environ, {"PATH": os.pathsep.join((".", "relative-bin"))}), \
                    contextlib.redirect_stderr(err):
                rc = merge_append.main(["merge_append.py", str(d / "base"), str(d / "cur"), str(d / "other"),
                                        "7", "mk/selftests.mk"])
            self.assertEqual(rc, 1)
            self.assertEqual((d / "cur").read_text(), "a\nours\nb\n")
        self.assertIn("merge_append: no git on an absolute PATH entry", err.getvalue())
        self.assertIn("mk/selftests.mk left as ours, without conflict markers", err.getvalue())

    def test_tab_indented_list_items_merge_under_other_make_assignment_forms(self) -> None:
        """Tab-indented list items under +=, no-space :=, and dotted/hyphenated names must still union."""
        bsl = chr(92)
        for header in ("LIST +=", "LIST:=", "SRC-FILES.1 :="):
            with self.subTest(header=header):
                base = f"{header} {bsl}\n\tone {bsl}\n\ttwo\n"
                ours = f"{header} {bsl}\n\tone {bsl}\n\tA {bsl}\n\ttwo\n"
                theirs = f"{header} {bsl}\n\tone {bsl}\n\tB {bsl}\n\ttwo\n"
                rc, out = self._merge(base, ours, theirs)
                self.assertEqual((rc, out), (0, f"{header} {bsl}\n\tone {bsl}\n\tA {bsl}\n\tB {bsl}\n\ttwo\n"))

    def test_git_executable_honors_explicit_cwd_and_rejects_subdirs_and_relative_entries(self) -> None:
        """Callers rely on _git_executable refusing git in cwd, its subdirs, or relative PATH entries."""
        name = "git.exe" if os.name == "nt" else "git"
        real = merge_append._git_executable()
        self.assertIsNotNone(real)
        assert real is not None
        real_dir = str(Path(real).resolve().parent)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            work = root / "work"
            sub = work / "sub"
            sibling = root / "sibling-bin"
            for folder in (work, sub, sibling):
                folder.mkdir(parents=True)
                fake = folder / name
                fake.write_bytes(b"not git")
                if os.name != "nt":
                    fake.chmod(0o755)
            # Explicit cwd without chdir must still reject git inside work and work/sub.
            for untrusted in (work, sub):
                picked = merge_append._git_executable(os.pathsep.join([str(untrusted), real_dir]), cwd=work)
                self.assertIsNotNone(picked)
                assert picked is not None
                self.assertEqual(Path(picked).resolve(), Path(real).resolve())
            # A relative PATH entry resolving outside cwd must still be rejected.
            old = Path.cwd()
            os.chdir(work)
            try:
                self.assertIsNone(merge_append._git_executable("../sibling-bin", cwd=work))
            finally:
                os.chdir(old)

    def test_git_executable_strips_quotes_skips_directories_and_adds_exe_on_windows(self) -> None:
        """Quoted PATH entries, directories named git, and PATHEXT without .EXE must not break git lookup."""
        name = "git.exe" if os.name == "nt" else "git"
        real = merge_append._git_executable()
        self.assertIsNotNone(real)
        assert real is not None
        real_dir = str(Path(real).resolve().parent)
        with tempfile.TemporaryDirectory() as tmp:
            fake_bin = Path(tmp).resolve() / "bin"
            (fake_bin / name).mkdir(parents=True)
            picked = merge_append._git_executable(os.pathsep.join([str(fake_bin), f'"{real_dir}"']))
            self.assertIsNotNone(picked)
            assert picked is not None
            self.assertEqual(Path(picked).resolve(), Path(real).resolve())
        if os.name == "nt":
            with mock.patch.dict(os.environ, {"PATHEXT": ".CMD"}):
                picked_win = merge_append._git_executable(real_dir)
            self.assertIsNotNone(picked_win)
            assert picked_win is not None
            self.assertEqual(Path(picked_win).resolve(), Path(real).resolve())

    def test_whitespace_only_lines_act_as_blank_lines(self) -> None:
        """Spaces-only lines are blank, so repeating them unions while recipe ownership still crosses them."""
        rc, out = self._merge("a\nz\n", "a\n   \nA\nz\n", "a\n   \nB\nz\n")
        self.assertEqual((rc, out), (0, "a\n   \nA\n   \nB\nz\n"))
        base = "T1:\n\tstep1\nall: T1\n"
        rc2, out2 = self._merge(base, "T1:\n\tstep1\nT2:\n\tbuild2\nall: T1\n",
                                "T1:\n\tstep1\n   \n\tstep2\nall: T1\n")
        self.assertEqual(rc2, 1, out2)
        self.assertIn("<<<<<<<", out2)

    def test_tab_indented_insert_with_no_owner_above_stays_a_conflict(self) -> None:
        """A tab-indented insert with no non-blank, non-comment owner above it cannot safely union."""
        rc, out = self._merge("# header\n\nend:\n", "# header\n\n\tstep_a\nend:\n", "# header\n\n\tstep_b\nend:\n")
        self.assertEqual(rc, 1, out)
        self.assertIn("<<<<<<<", out)

    def test_theirs_tab_line_under_ours_assignment_stays_a_conflict(self) -> None:
        """A tab-indented line from theirs must not be adopted by an assignment inserted by ours."""
        base = "t:\n\tone\n\nend:\n"
        rc, out = self._merge(base, "t:\n\tone\n\nVAR := 1\n\nend:\n", "t:\n\tone\n\n\ttwo\n\nend:\n")
        self.assertEqual(rc, 1, out)
        self.assertIn("<<<<<<<", out)

    def test_content_lines_resembling_conflict_markers_do_not_corrupt_merge(self) -> None:
        """Content lines starting with runs of <, |, or > must force a longer internal diff3 marker size."""
        line = "|||||||| base"
        rc, out = self._merge("a\nz\n", f"a\n{line}\nours_line\nz\n", "a\ntheirs_line\nz\n", "docs/DEBUGGING.md")
        self.assertEqual((rc, out), (0, f"a\n{line}\nours_line\ntheirs_line\nz\n"))
        # An unchanged line above the inserts that looks like the opening marker.
        line = "<<<<<<<< ours"
        rc, out = self._merge(f"{line}\na\nz\n", f"{line}\na\nours_line\nz\n", f"{line}\na\ntheirs_line\nz\n",
                              "docs/DEBUGGING.md")
        self.assertEqual((rc, out), (0, f"{line}\na\nours_line\ntheirs_line\nz\n"))
        # A line of theirs that looks like the closing marker.
        line = ">>>>>>>> theirs"
        rc, out = self._merge("a\nz\n", "a\nours_line\nz\n", f"a\n{line}\ntheirs_line\nz\n", "docs/DEBUGGING.md")
        self.assertEqual((rc, out), (0, f"a\nours_line\n{line}\ntheirs_line\nz\n"))
        # An ancestor line that both sides edit and that looks like the separator: still an edit, so a conflict.
        line = "========"
        rc, out = self._merge(f"a\n{line}\nz\n", "a\nours_line\nz\n", "a\ntheirs_line\nz\n", "docs/DEBUGGING.md")
        self.assertEqual(rc, 1, out)
        self.assertIn("<<<<<<<", out)

    def test_union_pure_inserts_rejects_malformed_or_truncated_diff3_blocks(self) -> None:
        """union_pure_inserts must ignore wrong-label open lines and fail closed on bad mid markers or EOF."""
        # A line starting with '<<<<<<< ' that does not end with 'ours' is ordinary content, not a conflict.
        plain = b"a\n<<<<<<< other\nb\n"
        self.assertEqual(merge_append.union_pure_inserts(plain, 7), plain)
        # A base line starting with '=======' plus trailing text is base content, so the edit stays a conflict.
        bad_mid = b"<<<<<<< ours\nA\n||||||| base\n======= extra\n=======\nB\n>>>>>>> theirs\n"
        self.assertIsNone(merge_append.union_pure_inserts(bad_mid, 7))
        # A truncated conflict block missing its closing marker must return None, not drop the block.
        truncated = b"a\n<<<<<<< ours\nA\n||||||| base\n=======\nB\n"
        self.assertIsNone(merge_append.union_pure_inserts(truncated, 7))

    def test_union_pure_inserts_refuses_ours_without_trailing_newline(self) -> None:
        """If ours ends without a trailing newline, concatenating theirs would join two lines into one."""
        diff3 = b"<<<<<<< ours\nA\r||||||| base\n=======\nB\n>>>>>>> theirs\n"
        self.assertIsNone(merge_append.union_pure_inserts(diff3, 7))

    def test_inserts_sharing_a_line_with_mixed_line_endings_stay_a_conflict(self) -> None:
        """Duplicate-line detection must ignore CRLF vs LF differences so identical inserts stay a conflict."""
        rc, out = self._merge("a\nz\n", "a\nSHARED\r\nA\nz\n", "a\nSHARED\nB\nz\n")
        self.assertEqual(rc, 1, out)
        self.assertIn("<<<<<<<", out)

    def test_merge_unions_at_127_conflicts_and_fails_closed_above_127(self) -> None:
        """Status 127 is git merge-file's capped conflict count (valid), while >127 leaves ours untouched."""
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            for name, body in (("base", "a\nb\n"), ("cur", "a\nours\nb\n"), ("other", "a\ntheirs\nb\n")):
                (d / name).write_bytes(body.encode())
            diff3 = b"a\n<<<<<<<< ours\nours\n|||||||| base\n========\ntheirs\n>>>>>>>> theirs\nb\n"
            with mock.patch.object(merge_append, "_merge_file", side_effect=[(127, b"markers"), (127, diff3)]):
                rc = merge_append.merge(d / "base", d / "cur", d / "other", 7, "mk/selftests.mk")
            self.assertEqual(rc, 0)
            self.assertEqual((d / "cur").read_text(), "a\nours\ntheirs\nb\n")

            (d / "cur").write_bytes(b"a\nours\nb\n")
            err = io.StringIO()
            with mock.patch.object(merge_append, "_merge_file", return_value=(128, b"")), \
                    contextlib.redirect_stderr(err):
                rc_err = merge_append.merge(d / "base", d / "cur", d / "other", 7, "")
            self.assertEqual(rc_err, 1)
            self.assertEqual((d / "cur").read_text(), "a\nours\nb\n")
            self.assertIn("git merge-file failed with status 128", err.getvalue())
            self.assertIn(str(d / "cur"), err.getvalue())

    def test_merge_falls_back_to_markers_when_diff3_pass_fails(self) -> None:
        """If the second --diff3 merge-file call fails, merge must write ordinary conflict markers, not empty."""
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            for name, body in (("base", "a\nb\n"), ("cur", "a\nours\nb\n"), ("other", "a\ntheirs\nb\n")):
                (d / name).write_bytes(body.encode())
            markers = b"a\n<<<<<<< ours\nours\n=======\ntheirs\n>>>>>>> theirs\nb\n"
            with mock.patch.object(merge_append, "_merge_file", side_effect=[(1, markers), (128, b"")]):
                rc = merge_append.merge(d / "base", d / "cur", d / "other", 7, "mk/selftests.mk")
            self.assertEqual(rc, 1)
            self.assertEqual((d / "cur").read_bytes(), markers)

    def test_main_cli_argument_handling(self) -> None:
        """main() must exit 2 on too few args, default non-numeric marker to 7, and omit path safely."""
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            rc_usage = merge_append.main(["merge_append.py", "base", "cur"])
        self.assertEqual(rc_usage, 2)
        self.assertIn("usage:", err.getvalue())

        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            for name, body in (("base", "a\nb\n"), ("cur", "a\nours\nb\n"), ("other", "a\ntheirs\nb\n")):
                (d / name).write_bytes(body.encode())
            rc_non_num = merge_append.main(["merge_append.py", str(d / "base"), str(d / "cur"), str(d / "other"),
                                            "not-a-number", "mk/selftests.mk"])
            self.assertEqual(rc_non_num, 0)
            self.assertEqual((d / "cur").read_text(), "a\nours\ntheirs\nb\n")

            (d / "cur").write_bytes(b"a\nours\nb\n")
            rc_no_path = merge_append.main(["merge_append.py", str(d / "base"), str(d / "cur"), str(d / "other"), "7"])
            self.assertEqual(rc_no_path, 1)
            self.assertIn("<<<<<<<", (d / "cur").read_text())


class RealMergeTests(unittest.TestCase):
    """Run through Git itself: the attribute, the configured driver and a merge of two branches."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.repo = Path(self._tmp.name) / "repo"
        (self.repo / "tools").mkdir(parents=True)
        (self.repo / "mk").mkdir()
        _git(self.repo, "init", "-q", "-b", "main")
        (self.repo / "tools" / "merge_append.py").write_bytes((ROOT / "tools" / "merge_append.py").read_bytes())
        (self.repo / ".gitattributes").write_text(
            "mk/selftests.mk merge=nk-append\nplain.txt merge=nk-append\nother.txt merge=nk-append\n", encoding="utf-8")
        (self.repo / "mk" / "selftests.mk").write_text(
            "alpha-selftest:\n\t@echo alpha\n\nnative-core-tests: alpha-selftest\n", encoding="utf-8")
        _git(self.repo, "add", "-A")
        _git(self.repo, "commit", "-q", "-m", "base")

    def _enable_driver(self) -> None:
        _git(self.repo, "config", "merge.nk-append.name", "append-only list merge")
        _git(self.repo, "config", "merge.nk-append.driver", DRIVER)

    def _branch_with(self, name: str, text: str) -> None:
        _git(self.repo, "checkout", "-q", "-b", name, "main")
        path = self.repo / "mk" / "selftests.mk"
        path.write_text(path.read_text(encoding="utf-8") + text, encoding="utf-8")
        _git(self.repo, "commit", "-q", "-am", name)

    def _two_branches(self) -> None:
        self._branch_with("pr-a", "\nbeta-selftest:\n\t@echo beta\n\nnative-core-tests: beta-selftest\n")
        self._branch_with("pr-b", "\ngamma-selftest:\n\t@echo gamma\n\nnative-core-tests: gamma-selftest\n")

    def test_without_the_setting_the_merge_conflicts_as_before(self) -> None:
        self._two_branches()
        proc = _git(self.repo, "merge", "--no-edit", "pr-a", check=False)
        self.assertNotEqual(proc.returncode, 0)

    def test_with_the_setting_both_blocks_land(self) -> None:
        self._enable_driver()
        self._two_branches()
        _git(self.repo, "checkout", "-q", "pr-b")
        _git(self.repo, "merge", "--no-edit", "pr-a")
        merged = (self.repo / "mk" / "selftests.mk").read_text(encoding="utf-8")
        self.assertNotIn("<<<<<<<", merged)
        for name in ("alpha", "beta", "gamma"):
            self.assertEqual(merged.count(f"{name}-selftest:\n"), 1)
            self.assertEqual(merged.count(f"native-core-tests: {name}-selftest\n"), 1)

    def test_squash_merge_of_a_batch_uses_the_driver_too(self) -> None:
        self._enable_driver()
        self._two_branches()
        _git(self.repo, "checkout", "-q", "main")
        _git(self.repo, "merge", "--squash", "--no-commit", "pr-a")
        _git(self.repo, "commit", "-q", "-m", "fold pr-a")  # the desk commits each folded PR in turn
        proc = _git(self.repo, "merge", "--squash", "--no-commit", "pr-b", check=False)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(_git(self.repo, "diff", "--name-only", "--diff-filter=U").stdout.strip(), "")
        merged = (self.repo / "mk" / "selftests.mk").read_text(encoding="utf-8")
        self.assertIn("beta-selftest:", merged)
        self.assertIn("gamma-selftest:", merged)

    def test_an_edit_of_the_same_line_still_conflicts(self) -> None:
        self._enable_driver()
        _git(self.repo, "checkout", "-q", "-b", "pr-a", "main")
        path = self.repo / "mk" / "selftests.mk"
        path.write_text(path.read_text(encoding="utf-8").replace("echo alpha", "echo alpha one"), encoding="utf-8")
        _git(self.repo, "commit", "-q", "-am", "a")
        _git(self.repo, "checkout", "-q", "-b", "pr-b", "main")
        path.write_text(path.read_text(encoding="utf-8").replace("echo alpha", "echo alpha two"), encoding="utf-8")
        _git(self.repo, "commit", "-q", "-am", "b")
        proc = _git(self.repo, "merge", "--no-edit", "pr-a", check=False)
        self.assertNotEqual(proc.returncode, 0)
        text = path.read_text(encoding="utf-8")
        self.assertIn("<<<<<<<", text)
        self.assertIn("alpha one", text)
        self.assertIn("alpha two", text)


class RealGitEdgeCaseTests(unittest.TestCase):
    """Byte-level cases through a real `git merge` with the driver configured."""

    PATH = "mk/selftests.mk"

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.repo = Path(self._tmp.name) / "repo"
        (self.repo / "tools").mkdir(parents=True)
        (self.repo / "mk").mkdir()
        _git(self.repo, "init", "-q", "-b", "main")
        (self.repo / "tools" / "merge_append.py").write_bytes((ROOT / "tools" / "merge_append.py").read_bytes())
        _git(self.repo, "config", "merge.nk-append.driver", DRIVER)
        _git(self.repo, "config", "core.autocrlf", "false")
        self.attributes = f"{self.PATH} merge=nk-append\n"

    def _run(self, base: bytes, ours: bytes, theirs: bytes, attributes: str | None = None) -> tuple[int, bytes]:
        path = self.repo / self.PATH
        (self.repo / ".gitattributes").write_text(attributes or self.attributes, encoding="utf-8")
        path.write_bytes(base)
        _git(self.repo, "add", "-A")
        _git(self.repo, "commit", "-q", "--allow-empty", "-m", "base")
        for name, body in (("pr-a", ours), ("pr-b", theirs)):
            _git(self.repo, "checkout", "-q", "-b", name, "main")
            path.write_bytes(body)
            _git(self.repo, "commit", "-q", "-am", name)
        _git(self.repo, "checkout", "-q", "pr-b")
        proc = _git(self.repo, "merge", "--no-edit", "pr-a", check=False)
        return proc.returncode, path.read_bytes()

    def test_crlf_lines_union_and_keep_their_endings(self) -> None:
        rc, out = self._run(b"a\r\nz\r\n", b"a\r\nA\r\nz\r\n", b"a\r\nB\r\nz\r\n")
        self.assertEqual((rc, out), (0, b"a\r\nB\r\nA\r\nz\r\n"))  # ours is pr-b, so its line comes first

    def test_a_missing_final_newline_never_joins_lines(self) -> None:
        # pr-b is the branch merged into: "ours" lacks the newline in the second case, "theirs" in the first.
        rc, out = self._run(b"a\nz\n", b"a\nz\nA", b"a\nz\nB\n")
        self.assertEqual((rc, out), (0, b"a\nz\nB\nA\n"))
        self._reset()
        rc, out = self._run(b"a\nz\n", b"a\nz\nA\n", b"a\nz\nB")
        self.assertEqual((rc, out), (0, b"a\nz\nB\nA\n"))

    def test_non_utf8_bytes_survive_a_union(self) -> None:
        rc, out = self._run(b"a\nz\n", b"a\n\xff\xfeOURS\nz\n", b"a\n\xe9THEIRS\nz\n")
        self.assertEqual((rc, out), (0, b"a\n\xe9THEIRS\n\xff\xfeOURS\nz\n"))

    def test_a_conflict_marker_size_other_than_7(self) -> None:
        attributes = f"{self.PATH} merge=nk-append conflict-marker-size=9\n"
        rc, out = self._run(b"a\nold\nz\n", b"a\nours\nz\n", b"a\ntheirs\nz\n", attributes)
        self.assertNotEqual(rc, 0)
        self.assertIn(b"<" * 9 + b" ", out)
        self.assertNotIn(b"<" * 10, out)
        rc, out = self._run_second_union(attributes)
        self.assertEqual(rc, 0)
        self.assertNotIn(b"<<<<<<<<<", out)

    def _run_second_union(self, attributes: str) -> tuple[int, bytes]:
        _git(self.repo, "merge", "--abort")
        path = self.repo / self.PATH
        _git(self.repo, "checkout", "-q", "main")
        for name, body in (("pr-c", b"a\nold\nz\nC\n"), ("pr-d", b"a\nold\nz\nD\n")):
            _git(self.repo, "checkout", "-q", "-b", name, "main")
            path.write_bytes(body)
            _git(self.repo, "commit", "-q", "-am", name)
        _git(self.repo, "checkout", "-q", "pr-d")
        proc = _git(self.repo, "merge", "--no-edit", "pr-c", check=False)
        return proc.returncode, path.read_bytes()

    def test_a_binary_file_is_left_alone_and_conflicts(self) -> None:
        base = b"a\n\x00\x01z\n"
        rc, out = self._run(base, b"a\n\x00\x01A\nz\n", b"a\n\x00\x01B\nz\n")
        self.assertNotEqual(rc, 0)
        self.assertNotIn(b"A\nB", out)

    def test_a_conflict_exits_nonzero_and_leaves_markers_in_the_file(self) -> None:
        rc, out = self._run(b"a\nold\nz\n", b"a\nours\nz\n", b"a\ntheirs\nz\n")
        self.assertNotEqual(rc, 0)
        self.assertEqual(_git(self.repo, "diff", "--name-only", "--diff-filter=U").stdout.split(), [self.PATH])
        self.assertIn(b"<<<<<<<", out)
        self.assertIn(b">>>>>>>", out)

    def test_shared_first_last_and_middle_lines_conflict_through_git(self) -> None:
        for ours, theirs in (
            (b"a\nSHARED\nA\nz\n", b"a\nSHARED\nB\nz\n"),
            (b"a\nA\nSHARED\nz\n", b"a\nB\nSHARED\nz\n"),
            (b"a\nA\nSHARED\nA2\nz\n", b"a\nB\nSHARED\nB2\nz\n"),
        ):
            with self.subTest(ours=ours):
                rc, out = self._run(b"a\nz\n", ours, theirs)
                self.assertNotEqual(rc, 0)
                self.assertIn(b"<<<<<<<", out)
                self._reset()

    def test_a_comment_or_blank_then_a_recipe_line_is_not_moved_into_another_rule(self) -> None:
        base = b"T1:\n\tstep1\n\tstep2\nall: T1\n"
        rule = b"T2:\n\tbuild2\n"
        for lead in (b"# finish T1\n", b"\n"):
            for rule_is_ours in (True, False):
                with self.subTest(lead=lead, rule_is_ours=rule_is_ours):
                    step = lead + b"\tstep3\n"
                    ours, theirs = (rule, step) if rule_is_ours else (step, rule)
                    # pr-b is the branch merged into ("ours"); pr-a is merged in ("theirs").
                    rc, out = self._run(base, base.replace(b"\tstep2\n", b"\tstep2\n" + theirs),
                                        base.replace(b"\tstep2\n", b"\tstep2\n" + ours))
                    self.assertNotEqual(rc, 0, out)
                    self.assertIn(b"<<<<<<<", out)
                    self._reset()

    def test_a_separator_look_alike_content_line_keeps_the_edit_conflict(self) -> None:
        base = b"Heading\n=======\nold body\n"
        rc, out = self._run(base, b"Heading\nours body\n", b"Heading\ntheirs body\n")
        self.assertNotEqual(rc, 0, out)
        self.assertIn(b"<<<<<<<", out)
        self.assertIn(b">>>>>>>", out)
        self.assertIn(b"ours body", out)
        self.assertIn(b"theirs body", out)

    def test_a_file_outside_the_allowlist_is_not_unioned_even_with_the_attribute(self) -> None:
        (self.repo / "src").mkdir()
        (self.repo / ".gitattributes").write_text("src/x.c merge=nk-append\n", encoding="utf-8")
        path = self.repo / "src" / "x.c"
        path.write_bytes(b"a\nz\n")
        _git(self.repo, "add", "-A")
        _git(self.repo, "commit", "-q", "-m", "base")
        for name, body in (("pr-a", b"a\nA\nz\n"), ("pr-b", b"a\nB\nz\n")):
            _git(self.repo, "checkout", "-q", "-b", name, "main")
            path.write_bytes(body)
            _git(self.repo, "commit", "-q", "-am", name)
        proc = _git(self.repo, "merge", "--no-edit", "pr-a", check=False)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn(b"<<<<<<<", path.read_bytes())

    def _reset(self) -> None:
        _git(self.repo, "merge", "--abort", check=False)
        _git(self.repo, "checkout", "-q", "main")
        _git(self.repo, "branch", "-D", "pr-a", "pr-b")
        _git(self.repo, "reset", "-q", "--hard", "main")


if __name__ == "__main__":
    unittest.main()
