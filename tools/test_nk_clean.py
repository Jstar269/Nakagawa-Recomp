# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Preview/allowlist safety contracts for tools/nk_clean.py (#368).

Every test here builds a synthetic workspace in a temporary directory only.
The invariants pinned are: dry-run deletes nothing; only allowlisted,
untracked, in-root files are ever selected; protected targets planted behind a
symlink or Windows junction inside an allowlisted root survive; age bounding
still previews first; and the Makefile / nk.ps1 entry points stay wired to the
same tool.
"""

from __future__ import annotations

import contextlib
import io
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
sys.path.insert(0, str(TOOLS))

import nk_clean  # noqa: E402
from makefile_text import read_makefile  # noqa: E402


def _write(path: Path, data: bytes = b"x") -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    return path


def _make_workspace(base: Path) -> Path:
    root = base / "ws"
    for marker in nk_clean.WORKSPACE_ANCHORS:
        _write(root / marker)
    return root


def _plant(root: Path) -> dict[str, Path]:
    planted: dict[str, Path] = {}
    _write(root / "build" / "game.o", b"abcd")
    _write(root / "build" / "sub" / "dir" / "file.bin", b"efghij")
    planted["tracked"] = _write(root / "build" / "keep_me.txt", b"tracked")
    _write(root / "logs" / "build_out_recomp.log", b"log1")
    _write(root / "logs" / "recomp_err.log", b"log2")
    planted["private_log"] = _write(root / "logs" / "oracle_run.log", b"secret run")
    planted["key"] = _write(root / "keys" / "secret.bin", b"key")
    planted["input"] = _write(root / "place_game_here" / "input.bin", b"input")
    _write(root / "scratch" / "stale.tmp", b"tmp")
    _write(root / "compile_commands.json", b"[]")
    return planted


def _run_main(root: Path, argv: list[str]) -> tuple[int, str, str]:
    """Run the CLI entry point against a synthetic workspace with nothing git-tracked."""
    out, err = io.StringIO(), io.StringIO()
    with mock.patch.object(nk_clean, "REPO_ROOT", root), \
            mock.patch.object(nk_clean, "git_tracked", return_value=frozenset()), \
            contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = nk_clean.main(argv)
    return code, out.getvalue(), err.getvalue()


def _windows_path(path: Path) -> str:
    """A path in Windows form. MSYS2's Python prints a Path with forward slashes, which cmd.exe's
    `mklink` reads as switches."""
    return str(path).replace("/", "\\")


def _make_dir_link(link: Path, target: Path) -> bool:
    link.parent.mkdir(parents=True, exist_ok=True)
    if os.name == "nt":
        proc = subprocess.run(
            ["cmd", "/c", "mklink", "/J", _windows_path(link), _windows_path(target)],
            capture_output=True, text=True, check=False,
        )
        return proc.returncode == 0
    try:
        os.symlink(target, link, target_is_directory=True)
    except OSError:
        return False
    return True


class DryRunTests(unittest.TestCase):
    def test_dry_run_deletes_nothing_and_renders_grouped_sizes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            planted = _plant(root)

            preview = nk_clean.plan_clean(root, tracked=frozenset())
            self.assertFalse(preview.errors, preview.errors)
            text = nk_clean.render(preview, confirm=False)

            self.assertIn("DRY-RUN", text)
            for category in ("build outputs", "logs", "tool scratch"):
                self.assertIn(f"[{category}]", text)
            self.assertIn("build/game.o", text)
            self.assertIn(nk_clean.format_size(4), text)
            self.assertIn("No files were deleted", text)
            for path in planted.values():
                self.assertTrue(path.exists(), f"dry-run touched {path}")
            self.assertTrue((root / "build" / "game.o").exists())

    def test_only_yes_confirms_and_an_inherited_confirm_variable_stays_a_dry_run(self) -> None:
        """A shell or CI job that exports CONFIRM=1 for another tool must not turn the plain
        invocation, which the docs present as the dry run, into a deletion."""
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            built = _write(root / "build" / "game.o", b"abcd")
            with mock.patch.dict(os.environ, {"CONFIRM": "1"}):
                code, out, _err = _run_main(root, [])
            self.assertEqual(code, 0, out)
            self.assertIn("DRY-RUN", out)
            self.assertTrue(built.exists(), "an inherited CONFIRM=1 deleted the plan")
            code, out, _err = _run_main(root, ["--yes"])
            self.assertEqual(code, 0, out)
            self.assertFalse(built.exists(), "--yes must still apply the plan")

    def test_a_planning_failure_is_not_reported_as_a_git_failure(self) -> None:
        """git ls-files and the plan fail for different reasons; each says its own."""
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            built = _write(root / "build" / "game.o", b"abcd")
            with mock.patch.object(nk_clean.os.path, "realpath",
                                   side_effect=PermissionError(13, "denied")):
                code, out, err = _run_main(root, ["--yes"])
            self.assertEqual(code, 1, out)
            self.assertIn("nk_clean: cannot plan the clean:", err)
            self.assertNotIn("git ls-files", err)
            self.assertTrue(built.exists())

            with mock.patch.object(nk_clean, "REPO_ROOT", root), \
                    mock.patch.object(nk_clean, "git_tracked",
                                      side_effect=OSError("not a git repository")), \
                    contextlib.redirect_stdout(io.StringIO()), \
                    contextlib.redirect_stderr(io.StringIO()) as git_err:
                self.assertEqual(nk_clean.main(["--yes"]), 1)
            self.assertIn("nk_clean: git ls-files failed: not a git repository",
                          git_err.getvalue())
            self.assertTrue(built.exists())

    def test_git_tracked_parses_nul_delimited_paths_and_raises_on_git_error(self) -> None:
        """git_tracked must parse NUL-separated output and fail closed on nonzero git exit so
        tracked files are never misclassified as untracked build debris."""
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            ok_proc = subprocess.CompletedProcess(
                args=["git"], returncode=0,
                stdout=b"build/a.o\x00build/sub/b.o\x00", stderr=b"",
            )
            with mock.patch.object(nk_clean.subprocess, "run", return_value=ok_proc):
                self.assertEqual(
                    nk_clean.git_tracked(root),
                    frozenset({"build/a.o", "build/sub/b.o"}),
                )
            fail_proc = subprocess.CompletedProcess(
                args=["git"], returncode=128,
                stdout=b"", stderr=b"fatal: not a git repository\n",
            )
            with mock.patch.object(nk_clean.subprocess, "run", return_value=fail_proc):
                with self.assertRaisesRegex(OSError, "not a git repository"):
                    nk_clean.git_tracked(root)

    def test_cli_forwards_flags_and_exits_nonzero_on_execute_failure(self) -> None:
        """CLI callers rely on --older-than and --include-title-outputs reaching plan_clean,
        and on a nonzero exit code when deletion fails during execute()."""
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            _write(root / "build" / "fresh.o", b"abcd")
            _write(root / "build" / "hst" / "hst_recomp.c", b"/* title */")

            code, out, _err = _run_main(root, ["--older-than", "7"])
            self.assertEqual(code, 0, out)
            self.assertIn("Age bound: 7 day(s)", out)
            self.assertNotIn("build/fresh.o", out)

            code, out, _err = _run_main(root, ["--include-title-outputs"])
            self.assertEqual(code, 0, out)
            self.assertIn("build/hst/hst_recomp.c", out)

            with mock.patch.object(
                nk_clean.os, "unlink", side_effect=PermissionError(13, "denied")
            ):
                code, _out, err = _run_main(root, ["--yes"])
            self.assertEqual(code, 1)
            self.assertIn("unlink failed", err)


class RenderTests(unittest.TestCase):
    def test_confirmed_run_with_scan_errors_says_nothing_is_deleted(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            _write(root / "build" / "game.o", b"abcd")
            preview = nk_clean.plan_clean(root, tracked=frozenset())
            preview.errors.append(("build/broken", "scan failed: denied"))
            text = nk_clean.render(preview, confirm=True)
            self.assertIn("REFUSED", text)
            self.assertIn("no files will be deleted", text)
            self.assertIn("No files were deleted", text)
            self.assertNotIn(f"{nk_clean.format_size(4)} will be deleted", text)
            self.assertNotIn("CLEAN (confirmed)", text)
            self.assertNotIn("selected for deletion", text)

    def test_skip_reasons_are_printed_with_the_kept_title_outputs_by_name(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            _write(root / "build" / "hst" / "hst_recomp.c")
            _write(root / "logs" / "stdout_run.log")
            _write(root / "build" / "keep_me.txt")
            preview = nk_clean.plan_clean(root, tracked=frozenset({"build/keep_me.txt"}))
            text = nk_clean.render(preview, confirm=False)
            self.assertIn("1 x title output; pass --include-title-outputs to clean it", text)
            self.assertIn("    build/hst\n", text)
            self.assertIn("1 x title run log; pass --include-title-outputs to clean it", text)
            self.assertIn("    logs/stdout_run.log\n", text)
            self.assertIn("1 x git-tracked; protected", text)
            self.assertNotIn("    build/keep_me.txt", text, "only kept title outputs are listed")
            self.assertIn("INCLUDE_TITLE=1", text)

    def test_age_bound_line_reports_the_excluded_bytes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            _write(root / "build" / "fresh.o", b"x" * 2048)
            preview = nk_clean.plan_clean(root, tracked=frozenset(), older_than_days=7)
            self.assertEqual(preview.age_excluded_bytes, 2048)
            text = nk_clean.render(preview, confirm=False)
            self.assertIn(f"1 newer file(s), {nk_clean.format_size(2048)} excluded", text)

    def test_format_size_boundaries_and_render_error_and_no_title_footer(self) -> None:
        """Users rely on exact binary unit boundaries in size reports, on seeing each ERROR line
        when a plan is refused, and on not being prompted for --include-title-outputs when no
        title outputs were kept."""
        self.assertEqual(nk_clean.format_size(1023), "1023 B")
        self.assertEqual(nk_clean.format_size(1024), "1.0 KiB")
        self.assertEqual(nk_clean.format_size(1024 * 1024), "1.0 MiB")

        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            _write(root / "build" / "game.o", b"abcd")
            clean_preview = nk_clean.plan_clean(root, tracked=frozenset())
            clean_text = nk_clean.render(clean_preview, confirm=False)
            self.assertNotIn("Title outputs were kept", clean_text)
            self.assertNotIn("INCLUDE_TITLE=1", clean_text)

            clean_preview.errors.append(("build/broken", "scan failed: denied"))
            err_text = nk_clean.render(clean_preview, confirm=True)
            self.assertIn("ERROR build/broken: scan failed: denied", err_text)


class NeverPruneTests(unittest.TestCase):
    def test_the_fixture_tree_is_never_pruned_where_it_lives(self) -> None:
        """Deleting the oracle build output must not prune the tracked fixture tree above it."""
        self.assertIn("tests/fixtures", nk_clean.NEVER_PRUNE)
        self.assertIn("tests/fixtures/psp_oracle/build", nk_clean.NEVER_PRUNE)
        self.assertNotIn("fixtures", nk_clean.NEVER_PRUNE, "the root folder the tree moved from")

    def test_no_allowlist_rule_starts_in_a_protected_component(self) -> None:
        """PROTECTED_COMPONENTS holds because no rule can scan or select inside one."""
        for rule in nk_clean.TREE_RULES + nk_clean.FILE_RULES:
            with self.subTest(rule=rule.rel):
                self.assertNotIn(rule.rel.split("/", 1)[0], nk_clean.PROTECTED_COMPONENTS)

    def test_pruning_removes_every_emptied_directory_and_keeps_rule_roots(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            for index in range(3):
                _write(root / "build" / "synthetic" / "b" / f"c{index}" / "f.o")
                _write(root / "build" / "synthetic" / f"d{index}.o")
            _write(root / "build" / "test" / "kept.txt")
            preview = nk_clean.plan_clean(root, tracked=frozenset({"build/test/kept.txt"}))
            self.assertEqual(len(preview.files), 6)
            self.assertEqual(nk_clean.execute(preview), [])
            self.assertFalse((root / "build" / "synthetic").exists())
            self.assertTrue((root / "build" / "test" / "kept.txt").exists())
            self.assertTrue((root / "build").is_dir())

    def test_emptying_logs_keeps_logs_dir_and_pruning_skips_reparse_dirs(self) -> None:
        """Emptying logs/ must keep the logs/ directory intact, and directory pruning must never
        rmdir a reparse point (junction/symlink) that appeared inside an output root."""
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = _make_workspace(base)
            _write(root / "logs" / "build_out_recomp.log", b"log")
            preview = nk_clean.plan_clean(root, tracked=frozenset())
            self.assertEqual(nk_clean.execute(preview), [])
            self.assertTrue((root / "logs").is_dir(), "logs/ directory was pruned")

            outside_empty = base / "outside_empty"
            outside_empty.mkdir()
            reparse_dir = root / "build" / "reparse_sub"
            if not _make_dir_link(reparse_dir, outside_empty):
                self.skipTest("cannot create a directory symlink/junction on this host")
            nk_clean._prune_empty_dirs(preview, [reparse_dir / "gone.o"])
            self.assertTrue(os.path.lexists(reparse_dir), "pruning removed a reparse directory")
            self.assertTrue(outside_empty.is_dir())


class SelectionTests(unittest.TestCase):
    def test_confirmed_delete_removes_exactly_the_previewed_set(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            _plant(root)
            tracked = frozenset({"build/keep_me.txt"})

            preview = nk_clean.plan_clean(root, tracked=tracked, include_title_outputs=True)
            selected = {f.rel for f in preview.files}
            self.assertEqual(
                selected,
                {
                    "build/game.o",
                    "build/sub/dir/file.bin",
                    "logs/build_out_recomp.log",
                    "logs/recomp_err.log",
                    "scratch/stale.tmp",
                    "compile_commands.json",
                },
            )
            self.assertNotIn("build/keep_me.txt", selected)
            self.assertNotIn("logs/oracle_run.log", selected)

            failures = nk_clean.execute(preview)
            self.assertEqual(failures, [])

            for rel in selected:
                self.assertFalse((root / rel).exists(), f"{rel} was previewed but not deleted")
            self.assertTrue((root / "build" / "keep_me.txt").exists(), "tracked file deleted")
            self.assertTrue((root / "logs" / "oracle_run.log").exists(), "private-run log deleted")
            self.assertTrue((root / "keys" / "secret.bin").exists(), "protected input deleted")
            self.assertTrue((root / "place_game_here" / "input.bin").exists(), "private input deleted")
            self.assertTrue((root / "build").exists(), "allowlisted root directory itself must remain")
            self.assertFalse((root / "build" / "sub").exists(), "emptied subdirectory should be pruned")
            self.assertTrue((root / "scratch").exists(), "rule roots are not removed")

    def test_older_than_bounds_the_selection_and_still_previews(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            _plant(root)
            old = _write(root / "build" / "old.o", b"old-object")
            now = time.time()
            stale = now - 10 * 86400
            os.utime(old, (stale, stale))

            preview = nk_clean.plan_clean(
                root, tracked=frozenset({"build/keep_me.txt"}), older_than_days=7, now=now,
                include_title_outputs=True,
            )
            selected = {f.rel for f in preview.files}
            self.assertIn("build/old.o", selected)
            self.assertNotIn("build/game.o", selected, "fresh file must be age-excluded")
            self.assertGreaterEqual(preview.age_excluded, 1)
            text = nk_clean.render(preview, confirm=False)
            self.assertIn("Age bound", text)

            failures = nk_clean.execute(preview)
            self.assertEqual(failures, [])
            self.assertFalse(old.exists())
            self.assertTrue((root / "build" / "game.o").exists(), "fresh file deleted by age-bounded run")

    def test_tree_root_replaced_by_regular_file_reports_specific_error(self) -> None:
        """If an allowlisted tree root is a regular file instead of a directory, planning must
        fail closed with a clear error rather than treating it as an empty or scannable dir."""
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            _write(root / "tmp", b"not a directory")
            preview = nk_clean.plan_clean(root, tracked=frozenset())
            self.assertIn(
                ("tmp", "allowlisted tree root is not a directory"),
                preview.errors,
            )

    def test_older_than_rejects_negative_allows_zero_and_excludes_exact_cutoff(self) -> None:
        """--older-than must refuse negative bounds, accept 0 days, and only select files
        strictly older than the cutoff timestamp (mtime == cutoff stays excluded)."""
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            now = 1_700_000_000.0
            at_cutoff = _write(root / "build" / "at_cutoff.o", b"cut")
            older = _write(root / "build" / "older.o", b"old")
            os.utime(at_cutoff, (now, now))
            os.utime(older, (now - 10.0, now - 10.0))

            with self.assertRaises(nk_clean.CleanRefusedError):
                nk_clean.plan_clean(root, tracked=frozenset(), older_than_days=-1, now=now)

            preview = nk_clean.plan_clean(root, tracked=frozenset(), older_than_days=0, now=now)
            selected = {entry.rel for entry in preview.files}
            self.assertIn("build/older.o", selected)
            self.assertNotIn("build/at_cutoff.o", selected)
            self.assertEqual(preview.age_excluded, 1)


class TitleOutputTests(unittest.TestCase):
    def test_title_outputs_and_run_logs_need_explicit_opt_in(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            _write(root / "build" / "hst" / "hst_recomp.c")          # private title output
            _write(root / "build" / "mygame" / "recomp.o")           # public default build
            _write(root / "build" / "synthetic2" / "x.o")            # public fixture build
            _write(root / "logs" / "stdout_run.log")                 # title run log
            _write(root / "logs" / "link_err.log")                   # ordinary build log
            default = nk_clean.plan_clean(root, tracked=frozenset())
            chosen = {entry.rel for entry in default.files}
            self.assertNotIn("build/hst/hst_recomp.c", chosen)
            self.assertNotIn("logs/stdout_run.log", chosen)
            self.assertIn("build/mygame/recomp.o", chosen)
            self.assertIn("build/synthetic2/x.o", chosen)
            self.assertIn("logs/link_err.log", chosen)
            skipped = {entry.rel for entry in default.skipped}
            self.assertIn("build/hst", skipped)
            opted = nk_clean.plan_clean(root, tracked=frozenset(), include_title_outputs=True)
            chosen_opted = {entry.rel for entry in opted.files}
            self.assertIn("build/hst/hst_recomp.c", chosen_opted)
            self.assertIn("logs/stdout_run.log", chosen_opted)

    def test_default_build_dir_holding_a_title_build_needs_opt_in(self) -> None:
        """build/mygame is where a title built without its own GAME_NAME lands (docs/PORTING.md)."""
        for output in ("mygame_recomp.c", "mygame_recomp_3.c", "mygame_recomp_funcs.h",
                       "mygame_image.bin", "mygame_imports.toml"):
            with self.subTest(output=output), tempfile.TemporaryDirectory() as tmp:
                root = _make_workspace(Path(tmp))
                _write(root / "build" / "mygame" / output)
                _write(root / "build" / "mygame" / "mygame.exe")
                default = nk_clean.plan_clean(root, tracked=frozenset())
                chosen = {entry.rel for entry in default.files}
                self.assertNotIn(f"build/mygame/{output}", chosen)
                self.assertNotIn("build/mygame/mygame.exe", chosen)
                self.assertIn("build/mygame", {entry.rel for entry in default.skipped})
                opted = nk_clean.plan_clean(root, tracked=frozenset(), include_title_outputs=True)
                self.assertIn(f"build/mygame/{output}", {entry.rel for entry in opted.files})

    def test_public_build_families_match_only_at_a_separator(self) -> None:
        """A title whose name merely starts like a public build family stays a title output."""
        for name in ("synthetic", "synthetic2", "synthetic_title2", "test", "test_nk_zip",
                     "platform-ladder", "production-smoke", "production-smoke-gap",
                     "production_smoke", "pspdev_phase5", "nakagawa_player",
                     "nakagawa_player_ui_test", "cosim", "mygame"):
            with self.subTest(public=name):
                self.assertTrue(nk_clean._is_public_build_dir(name))
        for name in ("testdrive", "psmfplayer", "production_title", "productionx",
                     "syntheticworld", "pspdevil", "nakagawa_playerx"):
            with self.subTest(title=name):
                self.assertFalse(nk_clean._is_public_build_dir(name))
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            _write(root / "build" / "testdrive" / "testdrive.exe")
            default = nk_clean.plan_clean(root, tracked=frozenset())
            self.assertNotIn("build/testdrive/testdrive.exe", {e.rel for e in default.files})
            self.assertIn("build/testdrive", {e.rel for e in default.skipped})

    def test_title_run_logs_are_marked_on_their_rules(self) -> None:
        marked = {rule.rel for rule in nk_clean.FILE_RULES if rule.title_output}
        self.assertEqual(marked, {"logs/stdout_run.log", "logs/stderr_run.log"})

    def test_title_run_frame_captures_need_opt_in(self) -> None:
        """build/snapshots holds the frames a (possibly private) title run's SR_FBSNAP wrote."""
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            _write(root / "build" / "snapshots" / "frame_0001.ppm")
            default = nk_clean.plan_clean(root, tracked=frozenset())
            self.assertNotIn("build/snapshots/frame_0001.ppm", {entry.rel for entry in default.files})
            self.assertIn("build/snapshots", {entry.rel for entry in default.skipped})
            opted = nk_clean.plan_clean(root, tracked=frozenset(), include_title_outputs=True)
            self.assertIn("build/snapshots/frame_0001.ppm", {entry.rel for entry in opted.files})

    def test_psp_run_records_in_the_oracle_host0_root_need_opt_in(self) -> None:
        """A host0 root under tests/fixtures/psp_oracle/build keeps a PSP run's report and log."""
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            oracle = root / "tests" / "fixtures" / "psp_oracle" / "build"
            _write(oracle / "probe.o")
            _write(oracle / "nakagawa_psp_oracle.elf")
            _write(oracle / "EBOOT.PBP")
            _write(oracle / "build-config.stamp")
            _write(oracle / "w6-size-bfff" / "dmac_size_matrix_cell.prx")
            _write(oracle / "w6-size-bfff" / "m1-01-dmac-boot3.json")         # runner report
            _write(oracle / "w6-size-bfff" / "dmac_size_matrix_cell_log.txt")  # host0 log
            _write(oracle / "w6-size-bfff" / "mpy_x.bin")                      # device dump
            default = nk_clean.plan_clean(root, tracked=frozenset())
            chosen = {entry.rel for entry in default.files}
            base = "tests/fixtures/psp_oracle/build"
            for built in ("probe.o", "nakagawa_psp_oracle.elf", "EBOOT.PBP", "build-config.stamp",
                          "w6-size-bfff/dmac_size_matrix_cell.prx"):
                self.assertIn(f"{base}/{built}", chosen)
            for record in ("w6-size-bfff/m1-01-dmac-boot3.json",
                           "w6-size-bfff/dmac_size_matrix_cell_log.txt", "w6-size-bfff/mpy_x.bin"):
                self.assertNotIn(f"{base}/{record}", chosen)
                self.assertIn(f"{base}/{record}", {entry.rel for entry in default.skipped})
            opted = nk_clean.plan_clean(root, tracked=frozenset(), include_title_outputs=True)
            self.assertIn(f"{base}/w6-size-bfff/m1-01-dmac-boot3.json",
                          {entry.rel for entry in opted.files})

    def test_non_source_recomp_files_and_dirs_in_default_build_dir_are_not_title_builds(
            self) -> None:
        """In build/mygame, only top-level regular title-pipeline files (.c/.h with _recomp,
        _image.bin, _imports.toml) mark a title build; an object file or subdirectory must not
        falsely suppress normal cleaning."""
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            _write(root / "build" / "mygame" / "mygame_recomp.o", b"obj")
            (root / "build" / "mygame" / "mygame_recomp.c").mkdir()
            preview = nk_clean.plan_clean(root, tracked=frozenset())
            self.assertIn("build/mygame/mygame_recomp.o", {entry.rel for entry in preview.files})
            self.assertNotIn("build/mygame", {entry.rel for entry in preview.skipped})


class ReparsePointTests(unittest.TestCase):
    def test_junction_target_outside_repo_is_never_selected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = _make_workspace(base)
            outside_dir = base / "outside" / "protected_dir"
            secret = _write(outside_dir / "secret.bin", b"secret")
            link = root / "build" / "link_to_protected"
            if not _make_dir_link(link, outside_dir):
                self.skipTest("cannot create a directory symlink/junction on this host")

            preview = nk_clean.plan_clean(root, tracked=frozenset())
            for entry in preview.files:
                self.assertNotIn("secret", entry.rel)
                self.assertNotIn("outside", entry.rel)
            skipped = [entry for entry in preview.skipped if "link_to_protected" in entry.rel]
            self.assertTrue(skipped, "reparse point must be reported as skipped")
            self.assertIn("never followed", skipped[0].reason)

            failures = nk_clean.execute(preview)
            self.assertEqual(failures, [])
            self.assertTrue(secret.exists(), "protected target behind the junction was deleted")
            self.assertTrue(link.exists(), "the junction entry itself is left in place")

    def test_junction_to_protected_root_inside_repo_is_never_followed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            vault = root / "keys" / "vault"
            secret = _write(vault / "secret.bin", b"secret")
            link = root / "build" / "vault_link"
            if not _make_dir_link(link, vault):
                self.skipTest("cannot create a directory symlink/junction on this host")

            preview = nk_clean.plan_clean(root, tracked=frozenset())
            self.assertFalse(any("secret" in entry.rel for entry in preview.files))

            failures = nk_clean.execute(preview)
            self.assertEqual(failures, [])
            self.assertTrue(secret.exists(), "junction into keys/ was followed")

    def test_allowlist_root_replaced_by_junction_selects_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = _make_workspace(base)
            elsewhere = base / "elsewhere"
            outside_file = _write(elsewhere / "payload.bin", b"payload")
            build = root / "build"
            build.mkdir(parents=True, exist_ok=True)
            link_tmp = base / "build-link"
            if not _make_dir_link(link_tmp, elsewhere):
                self.skipTest("cannot create a directory symlink/junction on this host")
            os.rmdir(build)
            os.rename(link_tmp, build)

            preview = nk_clean.plan_clean(root, tracked=frozenset())
            self.assertFalse(
                any(entry.rel.startswith("build/") for entry in preview.files),
                "contents behind a junctioned allowlisted root must not be selected",
            )
            failures = nk_clean.execute(preview)
            self.assertEqual(failures, [])
            self.assertTrue(outside_file.exists())

    def test_reparse_stat_detects_posix_symlink_mode(self) -> None:
        """On POSIX hosts without Windows st_file_attributes, _is_reparse_stat must still
        identify symlinks via S_ISLNK so links are never followed."""
        posix_link = mock.Mock(spec=os.stat_result, st_mode=stat.S_IFLNK | 0o777,
                               st_file_attributes=0)
        self.assertTrue(nk_clean._is_reparse_stat(posix_link))

    def test_allowlist_root_junction_is_skipped_without_entering_or_erroring(self) -> None:
        """When an allowlisted tree root is itself a junction, plan_clean must skip it without
        descending into its target or recording containment errors."""
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = _make_workspace(base)
            elsewhere = base / "elsewhere"
            _write(elsewhere / "payload.bin", b"payload")
            if not _make_dir_link(root / "build", elsewhere):
                self.skipTest("cannot create a directory symlink/junction on this host")

            preview = nk_clean.plan_clean(root, tracked=frozenset())
            self.assertEqual(preview.errors, [], "junctioned root should be skipped, not scanned")
            self.assertIn(
                nk_clean.SkippedEntry("build", "reparse point; never followed"),
                preview.skipped,
            )

    def test_file_rule_that_is_a_reparse_point_or_directory_is_skipped(self) -> None:
        """Exact-file rules must skip a reparse point with its own reason and skip a directory
        as not a regular file, never selecting either for deletion."""
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = _make_workspace(base)
            (root / "compile_commands.json").mkdir()
            target_dir = base / "outside_dir"
            target_dir.mkdir()
            if not _make_dir_link(root / "logs" / "build_out_recomp.log", target_dir):
                self.skipTest("cannot create a directory symlink/junction on this host")

            preview = nk_clean.plan_clean(root, tracked=frozenset())
            self.assertEqual(preview.files, [])
            self.assertIn(
                nk_clean.SkippedEntry("compile_commands.json", "not a regular file"),
                preview.skipped,
            )
            self.assertIn(
                nk_clean.SkippedEntry(
                    "logs/build_out_recomp.log", "reparse point; never followed"
                ),
                preview.skipped,
            )


class ContainmentTests(unittest.TestCase):
    def test_path_outside_repo_root_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = _make_workspace(base)
            root_real = os.path.realpath(os.path.abspath(root))
            outside = _write(base / "elsewhere" / "file.bin", b"out")
            inside = _write(root / "build" / "ok.o", b"in")

            nk_clean._require_within(root_real, inside)
            with self.assertRaises(nk_clean.CleanRefusedError):
                nk_clean._require_within(root_real, outside)

    def test_junction_on_an_intermediate_component_refuses_the_plan_and_deletes_nothing(
            self) -> None:
        """logs/ redirected by a junction: the plan lstats only the log file itself, so the
        containment check must refuse before the first unlink, wherever the junction points."""
        for where in ("outside", "inside"):
            with self.subTest(target=where), tempfile.TemporaryDirectory() as tmp:
                base = Path(tmp)
                root = _make_workspace(base)
                built = _write(root / "build" / "game.o", b"abcd")
                target = (base / "elsewhere") if where == "outside" else (root / "src" / "vault")
                redirected = _write(target / "build_out_recomp.log", b"not a build log")
                if not _make_dir_link(root / "logs", target):
                    self.skipTest("cannot create a directory symlink/junction on this host")

                preview = nk_clean.plan_clean(root, tracked=frozenset())
                self.assertIn("logs/build_out_recomp.log", {rel for rel, _ in preview.errors})
                self.assertNotIn("logs/build_out_recomp.log", {f.rel for f in preview.files})

                code, out, _err = _run_main(root, ["--yes"])
                self.assertEqual(code, 1, out)
                self.assertIn("REFUSED", out)
                self.assertTrue(built.exists(), "a containment failure still deleted build/")
                self.assertTrue(redirected.exists(), "the redirected log was deleted")

    def test_a_component_swapped_after_planning_deletes_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = _make_workspace(base)
            built = _write(root / "build" / "game.o", b"abcd")
            _write(root / "logs" / "build_out_recomp.log", b"log")
            preview = nk_clean.plan_clean(root, tracked=frozenset())
            self.assertFalse(preview.errors, preview.errors)
            self.assertIn("logs/build_out_recomp.log", {f.rel for f in preview.files})

            outside = _write(base / "elsewhere" / "build_out_recomp.log", b"outside")
            shutil.rmtree(root / "logs")
            if not _make_dir_link(root / "logs", base / "elsewhere"):
                self.skipTest("cannot create a directory symlink/junction on this host")

            failures = nk_clean.execute(preview)
            self.assertTrue(failures)
            self.assertEqual(failures[-1], nk_clean.NOTHING_DELETED)
            self.assertTrue(any(f.startswith("logs/build_out_recomp.log:") for f in failures))
            self.assertTrue(built.exists(), "files before the refused one were deleted")
            self.assertTrue(outside.exists())

    def test_non_workspace_directory_is_refused(self) -> None:
        """Running nk_clean against a directory missing workspace anchors must fail closed so it
        cannot clean an arbitrary folder."""
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            (root / "AGENTS.md").unlink()
            built = _write(root / "build" / "game.o", b"abcd")

            with self.assertRaisesRegex(nk_clean.CleanRefusedError, "AGENTS.md"):
                nk_clean.plan_clean(root, tracked=frozenset())

            code, _out, err = _run_main(root, ["--yes"])
            self.assertEqual(code, 1)
            self.assertIn("AGENTS.md", err)
            self.assertTrue(built.exists())

    def test_sibling_directory_sharing_root_prefix_is_refused_and_root_itself_is_within(
            self) -> None:
        """Containment must require a path separator boundary so a sibling directory whose name
        starts with the workspace name (ws_other vs ws) is refused, while root itself is valid."""
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = _make_workspace(base)
            root_real = os.path.realpath(os.path.abspath(root))
            sibling = _write(base / "ws_other" / "secret.bin", b"secret")

            nk_clean._require_within(root_real, root)
            with self.assertRaises(nk_clean.CleanRefusedError):
                nk_clean._require_within(root_real, sibling)

    def test_require_within_resolves_junction_escaping_root(self) -> None:
        """_require_within must resolve real paths so a junction inside the workspace pointing
        outside cannot pass containment by lexical prefix."""
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = _make_workspace(base)
            root_real = os.path.realpath(os.path.abspath(root))
            outside = _write(base / "outside" / "secret.bin", b"secret")
            if not _make_dir_link(root / "build" / "escape", outside.parent):
                self.skipTest("cannot create a directory symlink/junction on this host")

            with self.assertRaises(nk_clean.CleanRefusedError):
                nk_clean._require_within(root_real, root / "build" / "escape" / "secret.bin")

    def test_revalidate_refuses_reparse_and_directory_replacement_before_first_unlink(
            self) -> None:
        """If a planned file turns into a directory or a reparse point before execute(),
        revalidation must refuse the whole plan before the first unlink."""
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            first = _write(root / "build" / "a.o", b"a")
            second = _write(root / "build" / "b.o", b"b")
            preview = nk_clean.plan_clean(root, tracked=frozenset())

            second.unlink()
            second.mkdir()
            failures = nk_clean.execute(preview)
            self.assertEqual(failures[-1], nk_clean.NOTHING_DELETED)
            self.assertTrue(any("no longer a regular file" in f for f in failures))
            self.assertTrue(first.exists(), "first file was deleted despite second being a dir")

            second.rmdir()
            _write(second, b"b")
            real_lstat = os.lstat

            def fake_lstat(path: os.PathLike[str] | str) -> os.stat_result:
                if Path(path) == second:
                    return mock.Mock(spec=os.stat_result, st_mode=stat.S_IFLNK | 0o777,
                                     st_file_attributes=0)
                return real_lstat(path)

            with mock.patch.object(nk_clean.os, "lstat", side_effect=fake_lstat):
                failures = nk_clean.execute(preview)
            self.assertEqual(failures[-1], nk_clean.NOTHING_DELETED)
            self.assertTrue(any("reparse point appeared" in f for f in failures))
            self.assertTrue(first.exists(), "first file was deleted despite reparse appearance")

    def test_execute_revalidates_before_each_unlink_and_records_unlink_errors(self) -> None:
        """A file swapped after the pre-validation pass must still be caught by the per-file
        revalidation check before its own unlink, and an OS unlink failure must be reported."""
        with tempfile.TemporaryDirectory() as tmp:
            root = _make_workspace(Path(tmp))
            first = _write(root / "build" / "a.o", b"a")
            second = _write(root / "build" / "b.o", b"b")
            preview = nk_clean.plan_clean(root, tracked=frozenset())
            real_unlink = os.unlink
            unlinked: list[Path] = []

            def swap_second_on_first_unlink(path: os.PathLike[str] | str) -> None:
                target = Path(path)
                unlinked.append(target)
                real_unlink(target)
                if target == first:
                    real_unlink(second)
                    second.mkdir()

            with mock.patch.object(nk_clean.os, "unlink", side_effect=swap_second_on_first_unlink):
                failures = nk_clean.execute(preview)
            self.assertEqual(unlinked, [first], "second file must not be unlinked after swap")
            self.assertTrue(any("b.o: no longer a regular file" in f for f in failures))

            second.rmdir()
            third = _write(root / "build" / "c.o", b"c")
            preview2 = nk_clean.plan_clean(root, tracked=frozenset())
            with mock.patch.object(
                nk_clean.os, "unlink", side_effect=PermissionError(13, "denied")
            ):
                failures2 = nk_clean.execute(preview2)
            self.assertTrue(any("c.o: unlink failed:" in f for f in failures2))
            self.assertTrue(third.exists())


class CheckoutDryRunTests(unittest.TestCase):
    def test_cli_dry_run_against_this_checkout_deletes_nothing(self) -> None:
        env = dict(os.environ)
        env.pop("CONFIRM", None)
        proc = subprocess.run(
            [sys.executable, str(TOOLS / "nk_clean.py")],
            cwd=ROOT, capture_output=True, text=True, env=env, timeout=600, check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("DRY-RUN", proc.stdout)
        self.assertTrue((ROOT / "AGENTS.md").is_file())
        self.assertTrue((ROOT / "Makefile").is_file())


class EntryPointWiringTests(unittest.TestCase):
    def test_makefile_exposes_preview_first_clean_target(self) -> None:
        text = read_makefile(ROOT)
        catalog = text.split("PUBLIC_TARGETS :=", 1)[1].split("INTERNAL_TARGETS :=", 1)[0]
        self.assertIn("clean-preview", catalog)
        self.assertIn("HELP_DESCRIPTION_clean-preview :=", text)
        self.assertIn("tools/nk_clean.py", text)
        recipe = next(
            line for line in text.splitlines()
            if line.startswith("\t") and "tools/nk_clean.py" in line
        )
        self.assertIn("--yes", recipe)
        self.assertIn("$(filter 1,$(CONFIRM))", recipe)
        self.assertIn("$(filter command line,$(origin CONFIRM))", recipe)
        self.assertIn("$(if $(filter 1,$(INCLUDE_TITLE)),--include-title-outputs,)", recipe)
        self.assertIn("--older-than", recipe)

    def _make_dry_run(self, root: Path, *goals: str) -> subprocess.CompletedProcess[str]:
        make = shutil.which("mingw32-make") or shutil.which("make")
        if make is None:
            self.skipTest("no make on PATH")
        # Observe the values on every parse, including restarts after Make remakes
        # its includes. A failed $(shell ...) can still define an empty hash.
        observe = "$(info profiles:$(CODEGEN_PROFILE_HASH),$(RUNTIME_PROFILE_HASH),$(RECOMP_PROFILE_HASH))\n"
        return subprocess.run(
            [make, "--no-print-directory", "-n", "-f", "Makefile", "-f", "-",
             f"BUILD_ROOT={root.as_posix()}", f"BUILD_DIR={root.as_posix()}/ci",
             "GAME_NAME=ci", *goals],
            cwd=ROOT, input=observe, capture_output=True, text=True, timeout=120,
        )

    def test_make_preview_rejects_other_work_before_discovery(self) -> None:
        for goals in (
            ("clean-preview", "portable-core-objects"),
            ("portable-core-objects", "clean-preview"),
            ("help", "clean-preview", "portable-core-objects"),
            ("clean-preview", "CONFIRM=1", "portable-core-objects"),
            ("clean", "clean-preview"),
        ):
            with self.subTest(goals=goals), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp) / "build"
                proc = self._make_dry_run(root, *goals)
                self.assertEqual(proc.returncode, 2, proc.stderr)
                self.assertIn("clean-preview may only accompany help", proc.stderr)
                self.assertNotIn("build_profile:", proc.stderr)
                self.assertNotIn("profiles:", proc.stdout)
                self.assertNotIn("tools/nk_clean.py", proc.stdout)
                self.assertFalse(root.exists())

    def test_make_preview_and_help_skip_profiles(self) -> None:
        for goals in (
            ("clean-preview",), ("help", "clean-preview"), ("clean-preview", "help"),
            ("clean-preview", "clean-preview"), ("help",),
            ("clean", "NK_INFO_ONLY=1"), ("portable-core-objects", "NK_INFO_ONLY=1"),
        ):
            with self.subTest(goals=goals), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp) / "build"
                proc = self._make_dry_run(root, *goals)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertNotIn("build_profile:", proc.stderr)
                lines = [line for line in proc.stdout.splitlines() if line.startswith("profiles:")]
                self.assertEqual(set(lines), {"profiles:,,"})
                self.assertEqual("tools/nk_clean.py" in proc.stdout, "clean-preview" in goals)
                self.assertNotIn("--yes", proc.stdout)
                self.assertFalse(root.exists())

    def test_make_default_and_build_keep_profile_values(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "build"
            expected = None
            for goals in (("portable-core-objects",), ("help", "portable-core-objects"), ()):
                with self.subTest(goals=goals):
                    proc = self._make_dry_run(root, *goals)
                    self.assertEqual(proc.returncode, 0, proc.stderr)
                    self.assertNotIn("build_profile:", proc.stderr)
                    lines = [line for line in proc.stdout.splitlines() if line.startswith("profiles:")]
                    self.assertTrue(lines, proc.stdout)
                    for line in lines:
                        self.assertRegex(line, r"^profiles:[0-9a-f]{20}(,[0-9a-f]{20}){2}$")
                        if expected is None:
                            expected = line
                        self.assertEqual(line, expected)

    def test_make_confirms_only_from_its_command_line(self) -> None:
        make = shutil.which("mingw32-make") or shutil.which("make")
        if make is None:
            self.skipTest("no make on PATH")
        env = dict(os.environ)
        env.pop("INCLUDE_TITLE", None)
        env["CONFIRM"] = "1"
        # A scratch BUILD_ROOT: even a dry run's parse writes the SDL3 discovery fragment
        # beneath BUILD_ROOT, which must not be the checkout's build/.
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        build_root = Path(scratch.name).as_posix()
        inherited = subprocess.run(
            [make, "--no-print-directory", "-n", "clean-preview", f"BUILD_ROOT={build_root}"],
            cwd=ROOT, capture_output=True, text=True, env=env, timeout=600, check=False,
        )
        self.assertEqual(inherited.returncode, 0, inherited.stdout + inherited.stderr)
        line = next(x for x in inherited.stdout.splitlines() if "tools/nk_clean.py" in x)
        self.assertNotIn("--yes", line, "an inherited CONFIRM=1 must not confirm")
        env.pop("CONFIRM")
        explicit = subprocess.run(
            [make, "--no-print-directory", "-n", "clean-preview", f"BUILD_ROOT={build_root}",
             "CONFIRM=1", "INCLUDE_TITLE=1"],
            cwd=ROOT, capture_output=True, text=True, env=env, timeout=600, check=False,
        )
        self.assertEqual(explicit.returncode, 0, explicit.stdout + explicit.stderr)
        line = next(x for x in explicit.stdout.splitlines() if "tools/nk_clean.py" in x)
        self.assertIn("--yes", line)
        self.assertIn("--include-title-outputs", line)

    def test_frontend_exposes_clean_action(self) -> None:
        text = (ROOT / "nk.ps1").read_text(encoding="utf-8-sig")
        self.assertIn('"Clean"', text)
        self.assertIn("nk_clean.py", text)
        self.assertIn("[switch]$Yes", text)


if __name__ == "__main__":
    unittest.main()
