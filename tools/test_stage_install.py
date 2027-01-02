# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""tools/stage_install.py: the staged player install and its icon."""

from __future__ import annotations

import argparse
import bisect
import configparser
import contextlib
import hashlib
import io
import json
import math
import os
from pathlib import Path
import random
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
from unittest import mock
import unittest
import zipfile
import zlib

TOOLS = Path(__file__).resolve().parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import package_notices  # noqa: E402
import stage_install  # noqa: E402
from nk_core import package_cache  # noqa: E402
import stage_runtime_dlls  # noqa: E402
import verify_offline_rebuild as rebuild  # noqa: E402
from ci_test_shards import nightly_tier  # noqa: E402
from makefile_text import read_makefile  # noqa: E402
from nk_core.prereq_fetcher import BUNDLE_REQUIRED_FILES, stage_bundle, stage_sources  # noqa: E402
from test_package_notices import synthetic_elf, synthetic_pe  # noqa: E402


def _windows_path(path: Path) -> str:
    """A path in Windows form. MSYS2's Python prints a Path with forward slashes, which cmd.exe's
    `mklink` reads as switches and which a shortcut's stored target never has."""
    return str(path).replace("/", "\\")


_GIT_ENV = {
    "GIT_AUTHOR_NAME": "fixture", "GIT_AUTHOR_EMAIL": "fixture@example.invalid",
    "GIT_COMMITTER_NAME": "fixture", "GIT_COMMITTER_EMAIL": "fixture@example.invalid",
    "GIT_CONFIG_NOSYSTEM": "1",
}
#: Variables that would point a fixture's Git commands at another repository or index (a suite
#: run from a Git hook inherits them); the same list as tools/admit_paths.py.
_GIT_REPOSITORY_VARIABLES = (
    "GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY",
    "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_COMMON_DIR", "GIT_NAMESPACE",
)


def _fixture_git_env(**extra: str) -> dict[str, str]:
    env = {key: value for key, value in os.environ.items() if key not in _GIT_REPOSITORY_VARIABLES}
    return {**env, **_GIT_ENV, **extra}


def _fixture_repo(root: Path) -> Path:
    repo = root / "repo"
    (repo / "tools").mkdir(parents=True)
    (repo / "tools" / "nk_cli.py").write_text("print('cli')\n", encoding="utf-8")
    (repo / "assets").mkdir()
    (repo / "assets" / "prereq_manifest.json").write_text("{}\n", encoding="utf-8")
    env = _fixture_git_env()
    for command in (["init", "-q"], ["add", "-A"], ["commit", "-q", "-m", "fixture"]):
        subprocess.run(["git", "-C", str(repo), *command], check=True, env=env,
                       capture_output=True)
    return repo


def _link_or_copy(source: str, destination: str) -> None:
    try:
        os.link(source, destination)
    except OSError:  # another volume, or no hard links there
        shutil.copy2(source, destination)


def _add_player_assets(repo: Path) -> None:
    """The committed assets the player needs beside itself, which the Linux install stages from ``repo``."""
    for relative in (Path("assets") / "fonts" / "ui", Path("assets") / "redump"):
        shutil.copytree(stage_install.ROOT / relative, repo / relative, copy_function=_link_or_copy)
    music = stage_runtime_dlls.LAUNCHER_MUSIC_TRACK.parent
    shutil.copytree(stage_install.ROOT / music, repo / music, copy_function=_link_or_copy)


def _fake_stager(target: Path) -> list[str]:
    (target / "SDL3.dll").write_bytes(b"fixture")
    return ["SDL3.dll"]


def _nested_stager(target: Path) -> list[str]:
    """The fake DLL, plus what the real stager copies into folders beside the player (the UI fonts, the launcher
    music and the Redump list) under the names it returns for them. No DLL is resolved, so any host runs it."""
    nested = stage_runtime_dlls.stage_runtime_dlls(
        target, roots=[], search_dirs=[], notices=False, include_ui_fonts=True, repo_root=stage_install.ROOT)
    return sorted(_fake_stager(target) + nested)


@contextlib.contextmanager
def _failing_moves(blocked):
    """Every rename or replace for which ``blocked(source, target)`` is true fails, as when another program
    holds a file."""
    real_rename, real_replace = Path.rename, os.replace

    def rename(source, target):
        if blocked(source, Path(target)):
            raise PermissionError(13, "held by another program")
        return real_rename(source, target)

    def replace(source, target, **options):
        if blocked(Path(source), Path(target)):
            raise PermissionError(13, "held by another program")
        return real_replace(source, target, **options)

    with mock.patch.object(Path, "rename", rename), mock.patch.object(os, "replace", replace):
        yield


def _staged(path: Path) -> bool:
    return path.parent.name.startswith(".staging-")


class FixtureRepoTests(unittest.TestCase):
    def test_fixture_repo_ignores_an_inherited_git_dir_and_index(self):
        """A suite run from a Git hook inherits GIT_DIR and GIT_INDEX_FILE; the fixture commit must still land
        in the fixture repository, never in the repository those variables name."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            outer = root / "outer.git"
            with mock.patch.dict(os.environ, {"GIT_DIR": str(outer), "GIT_INDEX_FILE": str(root / "outer.index")}):
                repo = _fixture_repo(root)
            self.assertFalse(outer.exists(), "the fixture's Git commands acted on the inherited GIT_DIR")
            self.assertFalse((root / "outer.index").exists(), "the fixture wrote the inherited index")
            head = subprocess.run(["git", "-C", str(repo), "log", "-1", "--format=%s"], check=True,
                                  env=_fixture_git_env(), capture_output=True, text=True).stdout.strip()
            self.assertEqual(head, "fixture")


class IconTests(unittest.TestCase):
    # The picture itself is tested in tools/test_app_icon.py.
    def test_install_icon_is_the_app_icon_the_executables_carry(self):
        committed = (stage_install.ROOT / "assets" / "brand" / "nakagawa.ico").read_bytes()
        self.assertEqual(stage_install.app_icon(), committed)


class InstallTests(unittest.TestCase):
    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.root = Path(self._temp.name)
        self.repo = _fixture_repo(self.root)
        self.player = self.root / "nakagawa_player.exe"
        self.player.write_bytes(b"player")

    def tearDown(self):
        self._temp.cleanup()

    def test_install_has_release_layout_and_record(self):
        dest = self.root / "Nakagawa Recomp"
        record = stage_install.stage_install(dest, self.player, repo=self.repo,
                                             stage_dlls=_fake_stager)
        self.assertTrue((dest / "bin" / "nakagawa_player.exe").is_file())
        self.assertTrue((dest / "bin" / "SDL3.dll").is_file())
        self.assertTrue((dest / "source" / "tools" / "nk_cli.py").is_file())
        self.assertTrue((dest / "source" / "assets" / "prereq_manifest.json").is_file())
        self.assertTrue((dest / "nakagawa.ico").is_file())
        marker = json.loads((dest / stage_install.MARKER).read_text(encoding="utf-8"))
        self.assertEqual(marker["source_commit"], record["source_commit"])
        self.assertEqual(len(marker["source_commit"]), 40)
        self.assertEqual(marker["player"], "bin/nakagawa_player.exe")
        self.assertEqual([p.name for p in dest.iterdir() if p.name.startswith(".staging")], [])

    def test_reinstall_replaces_its_own_install(self):
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        (dest / "bin" / "stale.txt").write_text("old", encoding="utf-8")
        self.player.write_bytes(b"player v2")
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertFalse((dest / "bin" / "stale.txt").exists())
        self.assertEqual((dest / "bin" / "nakagawa_player.exe").read_bytes(), b"player v2")
        self.assertFalse((dest / "bin.old").exists())

    def test_a_failed_marker_replacement_removes_an_icon_that_was_absent(self):
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        icon = dest / "nakagawa.ico"
        icon.unlink()
        with _failing_moves(lambda source, target: _staged(source) and target.name == stage_install.MARKER), \
                self.assertRaisesRegex(stage_install.InstallError, "INSTALL_IN_USE"):
            stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertFalse(icon.exists())

    def test_a_blocked_icon_restore_keeps_the_previous_icon_for_retry(self):
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        icon = dest / "nakagawa.ico"
        icon.write_bytes(b"previous icon")
        old = dest / "nakagawa.ico.old"

        def blocked(source, target):
            return target.name == stage_install.MARKER or source == old

        with _failing_moves(blocked), self.assertRaisesRegex(stage_install.InstallError, "INSTALL_OLD_COPY_MOVED"):
            stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertEqual(old.read_bytes(), b"previous icon")
        with _failing_moves(lambda source, target: target.name == stage_install.MARKER), \
                self.assertRaisesRegex(stage_install.InstallError, "INSTALL_IN_USE"):
            stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertEqual(icon.read_bytes(), b"previous icon")
        self.assertFalse(old.exists())

    def test_a_first_install_interrupted_between_its_swaps_stays_owned(self):
        """A fresh folder that got its new bin/ but not source/ can still be staged again or uninstalled."""
        dest = self.root / "install"

        def blocked(source, target):
            # source/ cannot take its place and bin/ cannot go back, which is also what a stopped run leaves.
            return (source.name, target.name) == ("source", "source") or (source.name == "bin" and _staged(target))

        with _failing_moves(blocked), self.assertRaisesRegex(stage_install.InstallError, "INSTALL_OLD_COPY_MOVED"):
            stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertTrue((dest / "bin" / "nakagawa_player.exe").is_file())
        self.assertFalse((dest / "source").exists())
        self.assertIn(dest.resolve() / "bin", stage_install.plan_uninstall(dest)["remove"])
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertTrue((dest / "source" / "tools" / "nk_cli.py").is_file())

    def _update_with_failing_renames(self, dest: Path, *broken: str) -> str:
        """Stage v2 over ``dest`` while every rename whose source folder is named in ``broken`` and whose
        new name is ``bin`` fails, as when a virus scanner holds a file; return the refusal."""
        self.player.write_bytes(b"player v2")
        real = Path.rename

        def rename(source, target):
            if Path(target).name == "bin" and source.name in broken:
                raise PermissionError(13, "held by another program")
            return real(source, target)

        with mock.patch.object(Path, "rename", rename), \
                self.assertRaises(stage_install.InstallError) as refused:
            stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertEqual([path.name for path in dest.iterdir() if path.name.startswith(".staging")], [])
        return str(refused.exception)

    def test_an_update_whose_second_rename_fails_puts_the_old_copy_back(self):
        """#5962: bin/ was gone until the next try."""
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self._make_portable(dest / "bin")
        message = self._update_with_failing_renames(dest, "bin")
        self.assertIn("INSTALL_IN_USE", message)
        self.assertIn("The old one is still there", message)
        self.assertEqual((dest / "bin" / "nakagawa_player.exe").read_bytes(), b"player")
        self.assertTrue((dest / "bin" / "data" / "saves" / "UCUS00000.sav").is_file())
        self.assertFalse((dest / "bin.old").exists())
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self._assert_portable_kept(dest)

    def test_an_update_that_cannot_put_the_old_copy_back_says_where_it_is_and_never_deletes_it(self):
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        old = dest.resolve() / "bin.old"
        message = self._update_with_failing_renames(dest, "bin", "bin.old")
        self.assertIn("INSTALL_OLD_COPY_MOVED", message)
        self.assertIn(f"The old one is in {old}.", message)
        self.assertEqual((old / "nakagawa_player.exe").read_bytes(), b"player")
        # The next try found no bin/ and deleted the leftover, the only copy, before its own renames.
        self.assertIn(str(old), self._update_with_failing_renames(dest, "bin", "bin.old"))
        self.assertEqual((old / "nakagawa_player.exe").read_bytes(), b"player")
        # A try that can rename the leftover back but not the new folder ends with the old copy in place.
        self.assertIn("The old one is still there", self._update_with_failing_renames(dest, "bin"))
        self.assertEqual((dest / "bin" / "nakagawa_player.exe").read_bytes(), b"player")
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertEqual((dest / "bin" / "nakagawa_player.exe").read_bytes(), b"player v2")
        self.assertFalse(old.exists())

    def test_a_first_install_that_fails_leaves_no_half_copy(self):
        dest = self.root / "install"
        with _failing_moves(lambda source, target: _staged(source) and target.name == "source"), \
                self.assertRaises(stage_install.InstallError) as refused:
            stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertIn("INSTALL_IN_USE: the new source folder", str(refused.exception))
        self.assertNotIn("old one", str(refused.exception))
        self.assertEqual([path.name for path in dest.iterdir()], [stage_install.MARKER])
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertTrue((dest / "source" / "tools" / "nk_cli.py").is_file())

    def test_a_new_bin_that_cannot_go_back_is_named_and_the_users_data_is_never_deleted(self):
        """The undo fails too. The data already in the new bin/ must not follow it into the staging folder,
        which is deleted."""
        for stuck in ("data", "bin"):
            with self.subTest(stuck=stuck):
                dest = self.root / f"install-{stuck}"
                self.player.write_bytes(b"player")
                stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
                self._make_portable(dest / "bin")
                self.player.write_bytes(b"player v2")

                def blocked(source, target, stuck=stuck):
                    if source.name == "portable.txt":
                        return target.parent.name == "bin"
                    if stuck == "data":
                        return source.name == "data" and target.parent.name == "bin.old"
                    return source.name == "bin" and _staged(target)

                with _failing_moves(blocked), self.assertRaises(stage_install.InstallError) as refused:
                    stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
                message = str(refused.exception)
                self.assertIn("INSTALL_OLD_COPY_MOVED: portable.txt could not be moved into the new bin folder", message)
                self.assertIn(f"The old one is in {dest.resolve() / 'bin.old'}.", message)
                self.assertNotIn("rename that folder", message)  # a new bin/ is in the way
                self.assertEqual((dest / "bin.old" / "nakagawa_player.exe").read_bytes(), b"player")
                holder = dest / ("bin" if stuck == "data" else "bin.old")
                self.assertEqual((holder / "data" / "saves" / "UCUS00000.sav").read_bytes(), b"save")
                self.assertFalse((dest / "source.old").exists())
                stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
                self._assert_portable_kept(dest)

    def test_an_old_folder_that_cannot_be_deleted_is_no_failed_update(self):
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.player.write_bytes(b"player v2")
        real = shutil.rmtree

        def rmtree(path, *args, **kwargs):
            if Path(path).name == "bin.old":
                raise PermissionError(13, "held by another program")
            return real(path, *args, **kwargs)

        err = io.StringIO()
        with mock.patch.object(shutil, "rmtree", rmtree):
            with contextlib.redirect_stderr(err):
                stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
            self.assertIn(f"WARNING: {dest.resolve() / 'bin.old'} could not be removed", err.getvalue())
            self.assertEqual((dest / "bin" / "nakagawa_player.exe").read_bytes(), b"player v2")
            # Still held at the next try: refused by name, with the copy untouched.
            with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_IN_USE: .* could not be removed"):
                stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertEqual((dest / "bin" / "nakagawa_player.exe").read_bytes(), b"player v2")
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertFalse((dest / "bin.old").exists())

    def test_a_staged_folder_that_cannot_be_removed_does_not_hide_the_error(self):
        dest = self.root / "install"
        real = os.unlink

        def unlink(path, *args, **kwargs):
            if os.path.basename(path) == "SDL3.dll":
                raise PermissionError(13, "held by another program")
            return real(path, *args, **kwargs)

        with mock.patch.object(stage_install, "_replace_owned", side_effect=stage_install.InstallError("INJECTED")), \
                mock.patch.object(os, "unlink", unlink), self.assertRaisesRegex(stage_install.InstallError, "INJECTED"):
            stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)

    @staticmethod
    def _make_portable(bin_dir: Path) -> None:
        (bin_dir / "data" / "saves").mkdir(parents=True)
        (bin_dir / "data" / "saves" / "UCUS00000.sav").write_bytes(b"save")
        (bin_dir / "portable.txt").write_text("", encoding="utf-8")

    def _assert_portable_kept(self, dest: Path) -> None:
        self.assertEqual((dest / "bin" / "data" / "saves" / "UCUS00000.sav").read_bytes(), b"save")
        self.assertTrue((dest / "bin" / "portable.txt").is_file())
        self.assertEqual((dest / "bin" / "nakagawa_player.exe").read_bytes(), b"player v2")
        self.assertFalse((dest / "bin.old").exists())

    def test_restaging_a_portable_install_keeps_its_data_and_marker(self):
        """An update replaces the program in bin/, never the user's portable data beside it."""
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self._make_portable(dest / "bin")
        self.player.write_bytes(b"player v2")
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self._assert_portable_kept(dest)

    def test_portable_data_a_crashed_update_left_in_bin_old_moves_into_the_new_bin(self):
        for crash in ("between the renames", "after the swap"):
            with self.subTest(crash=crash):
                dest = self.root / crash.replace(" ", "-")
                self.player.write_bytes(b"player")
                stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
                self._make_portable(dest / "bin")
                (dest / "bin").rename(dest / "bin.old")
                if crash == "after the swap":
                    (dest / "bin").mkdir()
                    (dest / "bin" / "nakagawa_player.exe").write_bytes(b"half")
                self.player.write_bytes(b"player v2")
                stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
                self._assert_portable_kept(dest)

    def test_two_copies_of_the_portable_data_are_refused_untouched(self):
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self._make_portable(dest / "bin")
        (dest / "bin.old" / "data").mkdir(parents=True)
        (dest / "bin.old" / "data" / "other.sav").write_bytes(b"other")
        with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_PORTABLE_DATA_CONFLICT"):
            stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertEqual((dest / "bin" / "data" / "saves" / "UCUS00000.sav").read_bytes(), b"save")
        self.assertEqual((dest / "bin.old" / "data" / "other.sav").read_bytes(), b"other")
        self.assertEqual([p.name for p in dest.iterdir() if p.name.startswith(".staging")], [])

    def test_a_marker_that_is_not_the_tools_own_is_refused_before_anything_is_replaced(self):
        """Any folder can hold a file of the marker's name; staging checks it as uninstall does."""
        for name, text in (("empty", ""), ("foreign", '{"app": "something else"}'),
                           ("future", json.dumps({"schema_version": 99, "source_commit": "x",
                                                  "platform": "windows", "player": "bin/a.exe"}))):
            with self.subTest(marker=name):
                dest = self.root / f"marker-{name}"
                (dest / "bin").mkdir(parents=True)
                (dest / "bin" / "keep.txt").write_text("keep", encoding="utf-8")
                (dest / "source").mkdir()
                (dest / stage_install.MARKER).write_text(text, encoding="utf-8")
                before = sorted(str(path) for path in dest.rglob("*"))
                with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_MARKER_INVALID"):
                    stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
                self.assertEqual(sorted(str(path) for path in dest.rglob("*")), before)
                self.assertEqual((dest / "bin" / "keep.txt").read_text(encoding="utf-8"), "keep")

    def test_refuses_a_folder_it_did_not_create(self):
        dest = self.root / "someone-elses"
        dest.mkdir()
        (dest / "keep.txt").write_text("keep", encoding="utf-8")
        with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_DESTINATION_NOT_OWNED"):
            stage_install.stage_install(dest, self.player, repo=self.repo,
                                        stage_dlls=_fake_stager)
        self.assertEqual((dest / "keep.txt").read_text(encoding="utf-8"), "keep")

    def test_refuses_a_folder_the_windows_installer_set_up(self):
        """#2208: Setup.exe leaves unins000.exe beside the program and has its own uninstall; the stager
        must never share the folder, even though it holds no stager marker."""
        for name in ("unins000.exe", "unins000.dat"):  # Inno Setup's uninstaller and its data
            with self.subTest(name=name):
                dest = self.root / f"installed-{name}"
                dest.mkdir()
                (dest / name).write_bytes(b"inno")
                (dest / "bin").mkdir()
                with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_DESTINATION_INSTALLER_OWNED"):
                    stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
                self.assertEqual(sorted(path.name for path in dest.iterdir()), sorted([name, "bin"]))
        # Also when the folder carries a stager marker as well (a mixed folder is never safe to share).
        dest = self.root / "mixed"
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        (dest / "unins000.exe").write_bytes(b"inno")
        with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_DESTINATION_INSTALLER_OWNED"):
            stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)

    def test_uninstall_refuses_a_folder_the_windows_installer_set_up(self):
        """A mixed folder (stager marker plus Setup's files) must not be uninstalled from here: that would leave
        Setup's uninstaller and its Apps & features entry pointing at nothing."""
        dest = self.root / "mixed-uninstall"
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        (dest / "unins000.exe").write_bytes(b"inno")
        for call in (lambda: stage_install.plan_uninstall(dest),
                     lambda: stage_install.uninstall(dest),
                     lambda: stage_install.uninstall(dest, dry_run=True)):
            with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_DESTINATION_INSTALLER_OWNED"):
                call()
        self.assertTrue((dest / "bin" / "nakagawa_player.exe").is_file())
        self.assertTrue((dest / stage_install.MARKER).is_file())

    def test_missing_player_is_named(self):
        with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_PLAYER_MISSING"):
            stage_install.stage_install(self.root / "x", self.root / "absent.exe",
                                        repo=self.repo, stage_dlls=_fake_stager)

    def test_refuses_an_install_inside_the_source_tree(self):
        with self.assertRaisesRegex(stage_install.InstallError, "outside the source tree"):
            stage_install.stage_install(stage_install.ROOT / "build" / "install-test",
                                        self.player, repo=self.repo,
                                        stage_dlls=_fake_stager)

    def test_windows_install_writes_the_runtime_manifest(self):
        """The installed bin/ carries the same runtime identity record as the portable ZIP (#324)."""
        calls = []

        def fake_stage(target, **kwargs):
            calls.append(kwargs)
            return _fake_stager(target)

        with mock.patch.object(stage_install, "IS_WINDOWS", True), \
                mock.patch.object(stage_install.stage_runtime_dlls, "stage_runtime_dlls", fake_stage):
            stage_install.stage_install(self.root / "install", self.player, repo=self.repo)
        self.assertEqual(len(calls), 1)
        self.assertIs(calls[0].get("runtime_manifest"), True)

    def test_a_shortcut_starts_the_player_by_its_own_file_name(self):
        """#5962: the shortcut named nakagawa_player.exe whatever the staged file was called."""
        values = stage_install.shortcut_values(self.root / "Nak.lnk", self.root / "install", "--x", "my player.exe")
        self.assertEqual(Path(values["NK_TARGET"]), self.root / "install" / "bin" / "my player.exe")
        self.assertEqual(Path(values["NK_WORKDIR"]), self.root / "install" / "bin")
        self.assertEqual(values["NK_ARGS"], "--x")

    def test_the_written_shortcut_starts_the_player_it_is_given(self):
        """The writer hands the name on to PowerShell; a stand-in for it runs on every host."""
        link = self.root / "Nak.lnk"
        seen = []

        def run(command, *, env, **_options):
            seen.append(env)
            link.write_bytes(b"synthetic shortcut")
            return subprocess.CompletedProcess(command, 0, stdout=b"", stderr=b"")

        with mock.patch.object(stage_install, "IS_WINDOWS", True), \
                mock.patch.object(stage_install.subprocess, "run", run):
            stage_install.write_shortcut(link, self.root / "install", "--x", "my player.exe")
        self.assertEqual(len(seen), 1)
        self.assertEqual(Path(seen[0]["NK_TARGET"]), (self.root / "install" / "bin" / "my player.exe").resolve())
        self.assertEqual(seen[0]["NK_ARGS"], "--x")

    def test_a_program_of_this_bin_is_known_by_another_spelling_of_its_folder(self):
        """Windows gives a shortcut's target with other letter case or a short name; a link stands in for that."""
        real = self.root / "Install"
        (real / "bin").mkdir(parents=True)
        with mock.patch.object(os.path, "normcase", str.lower):
            self.assertTrue(stage_install._in_this_bin(self.root / "INSTALL" / "BIN" / "player.exe", real))
            self.assertFalse(stage_install._in_this_bin(self.root / "other" / "bin" / "player.exe", real))
        try:
            os.symlink(real, self.root / "alias", target_is_directory=True)
        except (OSError, NotImplementedError) as exc:
            self.skipTest(f"this host cannot make a symbolic link: {exc}")
        self.assertTrue(stage_install._in_this_bin(self.root / "alias" / "bin" / "player.exe", real))
        self.assertTrue(stage_install._in_this_bin(real / "bin" / "player.exe", self.root / "alias"))

    @unittest.skipUnless(os.name == "nt", "Windows shortcuts")
    def test_shortcut_targets_the_installed_player(self):
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        link = self.root / "Nakagawa Recomp.lnk"
        stage_install.write_shortcut(link, dest)
        script = ("$s=(New-Object -ComObject WScript.Shell).CreateShortcut($env:NK_LNK); "
                  "$s.TargetPath; $s.Arguments; $s.WorkingDirectory")
        result = subprocess.run(
            ["powershell", "-NoProfile", "-NonInteractive", "-Command", script],
            capture_output=True, text=True, check=True,
            env={**os.environ, "NK_LNK": str(link)})
        target, arguments, workdir = result.stdout.strip().splitlines()
        self.assertEqual(Path(target), (dest / "bin" / "nakagawa_player.exe").resolve())
        self.assertEqual(arguments, "")
        self.assertEqual(Path(workdir), (dest / "bin").resolve())

    @unittest.skipUnless(os.name == "nt", "Windows shortcuts")
    def test_shortcut_carries_the_player_app_id(self):
        """#2006: the .lnk's System.AppUserModel.ID is the launcher's and the game window's, so a
        pinned shortcut and both windows make one taskbar group."""
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        link = self.root / "Nakagawa Recomp.lnk"
        stage_install.write_shortcut(link, dest)
        self.assertEqual(stage_install.read_shortcut_app_id(link), "Nakagawa.Recomp")


    @unittest.skipUnless(os.name == "nt", "Windows shortcuts")
    def test_a_shortcut_that_starts_another_copy_is_not_replaced(self):
        """#2208: the installer writes the same shortcut name; replacing it would break that copy's shortcut."""
        first, second = self.root / "first", self.root / "second"
        for dest in (first, second):
            (dest / "bin").mkdir(parents=True)
            (dest / "bin" / "nakagawa_player.exe").write_bytes(b"MZ")
            (dest / "nakagawa.ico").write_bytes(b"ico")
        link = self.root / "Nakagawa Recomp.lnk"
        stage_install.write_shortcut(link, first)
        before = link.read_bytes()
        with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_SHORTCUT_OTHER_COPY"):
            stage_install.write_shortcut(link, second)
        self.assertEqual(link.read_bytes(), before)
        # The same copy re-stages over its own shortcut.
        stage_install.write_shortcut(link, first)
        # A stale shortcut (the other copy's program is gone) is replaced.
        (first / "bin" / "nakagawa_player.exe").unlink()
        stage_install.write_shortcut(link, second)
        self.assertEqual(Path(stage_install.read_shortcut_target(link)),
                         (second / "bin" / "nakagawa_player.exe").resolve())

    @unittest.skipUnless(os.name == "nt", "Windows shortcuts")
    def test_a_copy_in_a_folder_with_an_accented_letter_is_read_back_exactly(self):
        """PowerShell's redirected output was decoded in the wrong code page: the target of a copy under such a
        folder came back garbled (or as a decoding error), so the other-copy refusal was skipped."""
        first, second = self.root / "Caf\u00e9 \u00fc\u00df", self.root / "second"
        for dest in (first, second):
            (dest / "bin").mkdir(parents=True)
            (dest / "bin" / "nakagawa_player.exe").write_bytes(b"MZ")
            (dest / "nakagawa.ico").write_bytes(b"ico")
        link = self.root / "Nakagawa Recomp.lnk"
        stage_install.write_shortcut(link, first)
        self.assertEqual(stage_install.read_shortcut_target(link),
                         _windows_path((first / "bin" / "nakagawa_player.exe").resolve()))
        with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_SHORTCUT_OTHER_COPY"):
            stage_install.write_shortcut(link, second)

    @unittest.skipUnless(os.name == "nt", "PowerShell")
    def test_powershell_output_is_read_as_utf8(self):
        """The special folders (Desktop, Programs) are read through the same runner."""
        folder = "\\".join(("C:", "Users", "Café", "Desktop"))
        result = stage_install._run_powershell(
            "$env:NK_PROBE", "INSTALL_TEST", {**os.environ, "NK_PROBE": folder})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), folder)


class ShortcutRefusalThroughMainTests(unittest.TestCase):
    """main() checks every requested shortcut before it stages or writes anything (#2208)."""

    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.addCleanup(self._temp.cleanup)
        self.root = Path(self._temp.name)
        self.player = self.root / "player.exe"
        self.player.write_bytes(b"MZ")

    def _run(self, *arguments):
        err = io.StringIO()
        with mock.patch.object(stage_install, "IS_WINDOWS", True), \
                mock.patch.object(stage_install, "desktop_folder", return_value=self.root / "Desktop"), \
                mock.patch.object(stage_install, "start_menu_folder", return_value=self.root / "Start"), \
                mock.patch.object(stage_install, "stage_install") as staging, \
                mock.patch.object(stage_install, "read_shortcut_target", side_effect=self._target), \
                mock.patch.object(stage_install, "write_shortcut") as writer, \
                mock.patch.object(stage_install, "record_integration") as recorder, \
                contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            status = stage_install.main(["--dest", str(self.root / "install"), "--player", str(self.player),
                                         *arguments])
        return status, err.getvalue(), staging, writer, recorder

    def _target(self, shortcut):
        return str(self.root / "other" / "bin" / "nakagawa_player.exe")

    def test_a_refused_second_shortcut_leaves_nothing_staged_or_written(self):
        other = self.root / "other" / "bin"
        other.mkdir(parents=True)
        (other / "nakagawa_player.exe").write_bytes(b"MZ")
        (self.root / "Start").mkdir()
        (self.root / "Start" / stage_install.SHORTCUT_NAME).write_bytes(b"lnk")  # owned by the other copy
        status, err, staging, writer, recorder = self._run("--desktop-shortcut", "--start-menu-shortcut")
        self.assertEqual(status, 1)
        self.assertIn("INSTALL_SHORTCUT_OTHER_COPY", err)
        # A default build says what it always said (#3395 keeps the default's wording).
        self.assertIn("already starts another copy of Nakagawa (", err)
        staging.assert_not_called()
        writer.assert_not_called()
        recorder.assert_not_called()
        self.assertFalse((self.root / "install").exists())

    def test_a_shortcut_that_cannot_be_read_is_refused_before_staging(self):
        """#5962: it may be the user's own, and it was replaced."""
        (self.root / "Desktop").mkdir()
        shortcut = self.root / "Desktop" / stage_install.SHORTCUT_NAME
        shortcut.write_bytes(b"lnk")
        with mock.patch.object(self, "_target", return_value=""):
            status, err, staging, writer, _recorder = self._run("--desktop-shortcut")
        self.assertEqual(status, 1)
        self.assertIn(f"INSTALL_SHORTCUT_UNREADABLE: could not read what {shortcut} starts.", err)
        staging.assert_not_called()
        writer.assert_not_called()

    def test_this_copys_shortcut_is_replaced_and_starts_the_player_by_its_name(self):
        bin_dir = self.root / "install" / "bin"
        bin_dir.mkdir(parents=True)
        (bin_dir / "nakagawa_player.exe").write_bytes(b"MZ")  # the player before it was renamed
        (self.root / "Desktop").mkdir()
        (self.root / "Desktop" / stage_install.SHORTCUT_NAME).write_bytes(b"lnk")
        with mock.patch.object(self, "_target", return_value=str(bin_dir / "nakagawa_player.exe")):
            status, err, _staging, writer, _recorder = self._run("--desktop-shortcut")
        self.assertEqual((status, err), (0, ""))
        self.assertEqual(writer.call_args.args[3], "player.exe")

    def test_a_restage_with_another_player_name_does_not_leave_a_dead_shortcut(self):
        """The Windows half of #3921, which matters once a shortcut names the player's real file."""
        install = self.root / "install"
        (install / "bin").mkdir(parents=True)
        (install / "bin" / "old name.exe").write_bytes(b"MZ")
        shortcut = self.root / "Start" / stage_install.SHORTCUT_NAME
        shortcut.parent.mkdir()
        shortcut.write_bytes(b"lnk")
        (install / stage_install.MARKER).write_text(json.dumps({"integration": [str(shortcut)]}), encoding="utf-8")
        with mock.patch.object(self, "_target", return_value=str(install / "bin" / "old name.exe")):
            for flags in ((), ("--desktop-shortcut",)):
                with self.subTest(flags=flags):
                    status, err, staging, _writer, _recorder = self._run(*flags)
                    self.assertEqual(status, 1)
                    self.assertIn(f"INSTALL_SHORTCUT_STALE: {shortcut} starts ", err)
                    staging.assert_not_called()
            status, err, _staging, writer, _recorder = self._run("--start-menu-shortcut")
        self.assertEqual((status, err), (0, ""))
        self.assertEqual(writer.call_args.args[0], shortcut)

    def test_a_relative_custom_shortcut_is_recorded_as_an_absolute_path(self):
        """--uninstall accepts only an absolute recorded path, so a relative --shortcut is recorded absolute."""
        with contextlib.chdir(self.root):
            status, _, _, writer, recorder = self._run("--shortcut", "links/Nak.lnk")
        self.assertEqual(status, 0)
        expected = (self.root / "links" / "Nak.lnk").absolute()
        self.assertEqual(writer.call_args.args[0], expected)
        self.assertEqual(recorder.call_args.args[1], [expected])

    def test_each_shortcut_is_recorded_as_it_is_written(self):
        status, _, staging, writer, recorder = self._run("--desktop-shortcut", "--start-menu-shortcut")
        self.assertEqual(status, 0)
        self.assertEqual(writer.call_count, 2)
        self.assertEqual([call.args[1] for call in recorder.call_args_list],
                         [[self.root / "Desktop" / stage_install.SHORTCUT_NAME],
                          [self.root / "Start" / stage_install.SHORTCUT_NAME]])


class ShortcutFlagTests(unittest.TestCase):
    """--desktop-shortcut and --start-menu-shortcut through main(), with the install and the
    shortcut writer stubbed, so the routing is checked on any host."""

    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.addCleanup(self._temp.cleanup)
        self.root = Path(self._temp.name)
        self.desktop = self.root / "Desktop"
        self.programs = self.root / "Start Menu" / "Programs"
        self.written: list[Path] = []
        self.recorded: list[list[Path]] = []

        def fake_write(shortcut, dest, arguments, player_name):
            self.written.append(Path(shortcut))

        def fake_record(dest, paths):
            self.recorded.append([Path(path) for path in paths])

        for patcher in (
            mock.patch.object(stage_install, "stage_install",
                              return_value={"player": "bin/nakagawa_player.exe",
                                            "source_commit": "0" * 40}),
            mock.patch.object(stage_install, "desktop_folder", return_value=self.desktop),
            mock.patch.object(stage_install, "start_menu_folder", return_value=self.programs),
            mock.patch.object(stage_install, "write_shortcut", side_effect=fake_write),
            mock.patch.object(stage_install, "record_integration", side_effect=fake_record),
        ):
            patcher.start()
            self.addCleanup(patcher.stop)

    def _main(self, *flags: str) -> int:
        with contextlib.redirect_stdout(io.StringIO()):
            return int(stage_install.main(["--dest", str(self.root / "install"), *flags]))

    def test_start_menu_shortcut_goes_to_the_programs_folder(self):
        with mock.patch.object(stage_install, "IS_WINDOWS", True):
            self.assertEqual(self._main("--start-menu-shortcut"), 0)
        self.assertEqual(self.written, [self.programs / "Nakagawa Recomp.lnk"])
        self.assertEqual(self.recorded, [[self.programs / "Nakagawa Recomp.lnk"]])

    def test_both_shortcuts_are_written_and_each_recorded_as_written(self):
        with mock.patch.object(stage_install, "IS_WINDOWS", True):
            self.assertEqual(self._main("--desktop-shortcut", "--start-menu-shortcut"), 0)
        both = [self.desktop / "Nakagawa Recomp.lnk", self.programs / "Nakagawa Recomp.lnk"]
        self.assertEqual(self.written, both)
        # Recorded as each is written (record_integration keeps what was recorded before), so a later failure
        # still leaves the earlier shortcuts in the marker for --uninstall.
        self.assertEqual(self.recorded, [[path] for path in both])

    def test_no_flag_writes_no_shortcut(self):
        with mock.patch.object(stage_install, "IS_WINDOWS", True):
            self.assertEqual(self._main(), 0)
        self.assertEqual(self.written, [])
        self.assertEqual(self.recorded, [])

    def test_start_menu_flag_on_linux_writes_the_application_entry(self):
        entry = self.root / "applications" / "nakagawa-recomp.desktop"
        icon = self.root / "icons" / "nakagawa-recomp.png"
        with mock.patch.object(stage_install, "IS_WINDOWS", False), \
                mock.patch.object(stage_install, "write_desktop_entry",
                                  return_value=[entry, icon]) as write_entry:
            self.assertEqual(self._main("--start-menu-shortcut"), 0)
        write_entry.assert_called_once()
        self.assertEqual(self.written, [])
        self.assertEqual(self.recorded, [[entry, icon]])


class AppIdentityTests(unittest.TestCase):
    """#2006: the launcher, the game window (sdl3vk.c) and the shortcuts this tool writes carry
    one identity. #3395: all three read it from one place, the defaults block of
    src/core/nk_platform.h (tools/test_app_identity.py covers a renamed build)."""

    @staticmethod
    def _defines(path: Path, prefix: str) -> dict[str, str]:
        text = path.read_text(encoding="utf-8")
        return {name: value for name, value in
                re.findall(rf'#define {prefix}(\w+) (\S+)', text)}

    def test_launcher_game_and_shortcuts_share_one_identity(self):
        shared = self._defines(stage_install.ROOT / "src" / "core" / "nk_platform.h", "NK_APP_")
        self.assertEqual({name: shared[name] for name in ("USER_MODEL_ID", "DESKTOP_ID")},
                         {"USER_MODEL_ID": '"Nakagawa.Recomp"', "DESKTOP_ID": '"nakagawa-recomp"'})
        self.assertIn('#define NK_APP_NAME "Nakagawa Recomp"\n',
                      (stage_install.ROOT / "src" / "core" / "nk_platform.h").read_text(encoding="utf-8"))
        launcher = self._defines(stage_install.ROOT / "src" / "core" / "nk_launch.h", "NK_APP_")
        self.assertEqual(launcher, {}, "the launcher's header defines no copy")
        game = self._defines(stage_install.ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c",
                             "SDL3VK_APP_")
        self.assertEqual(game, {"USER_MODEL_ID": "NK_APP_USER_MODEL_ID", "DESKTOP_ID": "NK_APP_DESKTOP_ID",
                                "NAME": "NK_APP_NAME"}, "the game window's names are the launcher's macros")
        self.assertEqual(stage_install.APP_USER_MODEL_ID, "Nakagawa.Recomp")
        self.assertEqual(stage_install.APP_DESKTOP_ID, "nakagawa-recomp")
        self.assertEqual(stage_install.DESKTOP_ENTRY_NAME, "nakagawa-recomp.desktop")
        self.assertEqual(stage_install.SHORTCUT_NAME, "Nakagawa Recomp.lnk")

    def test_launcher_sets_the_identity_before_anything_else_in_main(self):
        # The launcher's process takes the shared ID (player_host.c) as main()'s first act after
        # the UTF-8 setup, before any window or SDL message box can open under another ID. Only
        # the library-search limit comes before both: it must precede every run-time load.
        host = (stage_install.ROOT / "src" / "player" / "player_host.c").read_text(encoding="utf-8")
        body = host[host.index("void player_host_set_app_identity(void) {"):]
        body = body[:body.index("\n}\n")]
        self.assertIn('SetCurrentProcessExplicitAppUserModelID(L"" NK_APP_USER_MODEL_ID)', body)
        self.assertIn("SDL_SetAppMetadata(NK_APP_NAME, NULL, NK_APP_DESKTOP_ID)", body)
        main = (stage_install.ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        start = main[main.index("int main(int argc, char *argv[]) {"):]
        calls = [line.strip() for line in start.splitlines()[1:]
                 if line.strip() and not line.strip().startswith(("/*", "*", "//"))
                 and not line.strip().endswith("*/")]
        self.assertEqual(calls[:3], [
            "const bool library_search_hardened = nk_platform_harden_library_search();",
            "(void)nk_platform_init_utf8_main(&argc, &argv);",
            "player_host_set_app_identity();"])

    def test_shortcut_path_reaches_the_shell_with_backslashes(self):
        # MSYS2's Python joins paths with '/', and the shell's property store refuses those.
        from pathlib import PurePosixPath
        self.assertEqual(stage_install._shell_path(PurePosixPath("D:/Games/My Apps/Nakagawa Recomp.lnk")),
                         "D:\\Games\\My Apps\\Nakagawa Recomp.lnk")

    def test_app_user_model_id_follows_the_windows_rules(self):
        # Windows: at most 128 characters, no spaces, dot-separated sections.
        value = stage_install.APP_USER_MODEL_ID
        self.assertLessEqual(len(value), 128)
        self.assertNotIn(" ", value)
        self.assertGreaterEqual(value.count("."), 1)


def _add_notice_sources(repo: Path) -> None:
    """The licence texts and project notices the notice bundle reads from ``repo``, so a Linux install of the
    fixture repository writes the same THIRD_PARTY_NOTICES as one of this checkout."""
    native = package_notices.load_component_inventory()["native"]
    records = [*native["dlls"].values(), *native.get("linked_components", []),
               *native.get("host_resolved_components", []), native["project_output"]]
    names = {entry["file"] for record in records for entry in record.get("license_texts", [])}
    for relative in sorted(names | set(package_notices.PROJECT_NOTICE_FILES)):
        destination = repo / relative
        if destination.exists():
            continue
        destination.parent.mkdir(parents=True, exist_ok=True)
        _link_or_copy(str(stage_install.ROOT / relative), str(destination))


class LinuxLibrarySearchTests(unittest.TestCase):
    def test_linux_search_follows_pkg_config_then_the_library_folders(self):
        answers = {("pkg-config", "--variable=libdir", "sdl3"): "/opt/sdl/lib",
                   ("pkg-config", "--variable=libdir", "sdl3-ttf"): "/opt/sdl/lib",
                   ("gcc", "-print-multiarch"): "aarch64-linux-gnu"}
        dirs = stage_runtime_dlls.default_linux_search_dirs(lambda command: answers.get(tuple(command), ""))
        self.assertEqual([d.as_posix() for d in dirs],
                         ["/opt/sdl/lib", "/usr/local/lib", "/usr/local/lib64", "/usr/lib/aarch64-linux-gnu",
                          "/usr/lib64", "/usr/lib"])
        dirs = stage_runtime_dlls.default_linux_search_dirs(lambda command: "")
        self.assertEqual([d.as_posix() for d in dirs],
                         ["/usr/local/lib", "/usr/local/lib64", "/usr/lib/x86_64-linux-gnu", "/usr/lib64",
                          "/usr/lib"])


def _release_file(soname: str, release: str) -> str:
    """The file an SDL3 or SDL3_ttf build installs for ``release`` (``3.4.22`` -> ``<soname>.4.22``)."""
    _major, minor, micro = release.split(".")
    return f"{soname}.{minor}.{micro}"


def _sdl_revision(release: str) -> bytes:
    """The ``SDL_GetRevision`` string an SDL3 build of ``release`` carries in its read-only data, as
    NUL-terminated bytes (synthetic: never taken from a real SDL3 file)."""
    return b"\0SDL-" + release.encode("ascii") + b"-0fixture\0"


def _symlink_or_copy(target: Path, link: Path) -> bool:
    """``link`` -> ``target`` as a symbolic link, or a copy where the host cannot make one; True for a link."""
    try:
        os.symlink(target.name, link)
        return True
    except (OSError, NotImplementedError):
        shutil.copyfile(target, link)
        return False


def desktop_entry_section(entry: Path) -> dict[str, str]:
    """The raw ``[Desktop Entry]`` values of ``entry``, as a desktop reads its lines (no INI rules)."""
    lines = entry.read_text(encoding="utf-8").split("\n")
    assert lines[0] == "[Desktop Entry]" and lines[-1] == "", lines
    return dict(line.split("=", 1) for line in lines[1:-1])


def desktop_string(raw: str) -> str:
    r"""Read one value of type string as the Desktop Entry spec says: the spaces around it are
    dropped, then ``\\``, ``\s``, ``\t``, ``\n`` and ``\r`` are the only escapes. Any other
    backslash is an error here, so a value that was not escaped fails the test."""
    raw = raw.strip(" ")
    out, index = [], 0
    while index < len(raw):
        char = raw[index]
        if char == "\\":
            index += 1
            if index == len(raw) or raw[index] not in "\\stnr":
                raise ValueError(f"bad escape in desktop entry value {raw!r}")
            char = {"\\": "\\", "s": " ", "t": "\t", "n": "\n", "r": "\r"}[raw[index]]
        out.append(char)
        index += 1
    return "".join(out)


def desktop_exec_words(raw: str) -> list[str]:
    r"""The command line of an ``Exec`` value: the string rule first, then the spec's quoting (inside
    double quotes a backslash goes before ``"``, a backtick, ``$`` and ``\``; ``%%`` is a percent
    sign). An unquoted reserved character or any other backslash in quotes is an error."""
    text = desktop_string(raw)
    words, word, index, quoted, started = [], [], 0, False, False
    while index < len(text):
        char = text[index]
        if quoted:
            if char == '"':
                quoted = False
            elif char == "\\":
                index += 1
                if index == len(text) or text[index] not in '"`$\\':
                    raise ValueError(f"bad quoted escape in Exec {text!r}")
                word.append(text[index])
            elif char in "`$":
                raise ValueError(f"unescaped {char!r} in Exec {text!r}")
            elif char == "%":
                index += 1
                if index == len(text) or text[index] != "%":
                    raise ValueError(f"field code inside quotes in Exec {text!r}")
                word.append("%")
            else:
                word.append(char)
        elif char == '"':
            quoted, started = True, True
        elif char == " ":
            if started:
                words.append("".join(word))
                word, started = [], False
        elif char in "\t\n'\\><~|&;$*?#()`":
            raise ValueError(f"unquoted reserved character {char!r} in Exec {text!r}")
        else:
            word.append(char)
            started = True
        index += 1
    if quoted:
        raise ValueError(f"unterminated quote in Exec {text!r}")
    if started:
        words.append("".join(word))
    return words


class LinuxInstallTests(unittest.TestCase):
    """The Linux branch, exercised on any host by patching the platform flag.

    The libraries are synthetic ELF files (no compiler) in a folder the stager is pointed at, so the host's
    own SDL3 never feeds them.
    """

    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.addCleanup(self._temp.cleanup)
        self.root = Path(self._temp.name)
        self.repo = _fixture_repo(self.root)
        _add_player_assets(self.repo)
        _add_notice_sources(self.repo)
        self.player = self.root / "nakagawa_player"
        self.player.write_bytes(synthetic_elf(needed=("libSDL3.so.0", "libm.so.6", "libc.so.6")))
        # The library folder as an SDL3 install lays it out: the soname is a link to the versioned file,
        # of the release each licence record describes.
        self.libs = self.root / "lib"
        self.libs.mkdir()
        records = package_notices.known_runtime_dlls()
        self.sdl3_release = records["libsdl3.so.0"]["version"]
        self.sdl3_file = _release_file("libSDL3.so.0", self.sdl3_release)
        self.ttf_file = _release_file("libSDL3_ttf.so.0", records["libsdl3_ttf.so.0"]["version"])
        self.sdl3_bytes = self.sdl3_of(self.sdl3_release)
        (self.libs / self.sdl3_file).write_bytes(self.sdl3_bytes)
        self.sdl3_is_link = _symlink_or_copy(self.libs / self.sdl3_file, self.libs / "libSDL3.so.0")
        self.write_ttf(("libSDL3.so.0", "libm.so.6", "libgcc_s.so.1", "libc.so.6"))
        if not self.sdl3_is_link:
            # A host that cannot make a link holds copies under the sonames; the file each would
            # resolve to is the one fact it cannot show, so only that answer is supplied.
            copies: dict[str, str] = {"libSDL3.so.0": self.sdl3_file, "libSDL3_ttf.so.0": self.ttf_file}
            real_name = stage_runtime_dlls._linux_real_file_name

            def resolved_name(path: Path) -> str:
                path = Path(path)
                name: str = copies[path.name] if path.parent == self.libs and path.name in copies else real_name(path)
                return name

            patcher = mock.patch.object(stage_runtime_dlls, "_linux_real_file_name", side_effect=resolved_name)
            patcher.start()
            self.addCleanup(patcher.stop)
        # A space in the data home exercises quoting of every path the entry holds.
        self.data = self.root / "xdg data"
        environment = {key: value for key, value in os.environ.items() if key not in ("SDL3_SO", "SDL3_TTF_SO")}
        environment["XDG_DATA_HOME"] = str(self.data)
        for patcher in (
            mock.patch.object(stage_install, "IS_WINDOWS", False),
            mock.patch.dict(os.environ, environment, clear=True),
            mock.patch.object(stage_runtime_dlls, "default_linux_search_dirs", return_value=[self.libs]),
        ):
            patcher.start()
            self.addCleanup(patcher.stop)

    @staticmethod
    def sdl3_of(*releases: str) -> bytes:
        """A synthetic libSDL3.so.0 whose content carries the revision string of each of ``releases``."""
        data: bytes = synthetic_elf(soname="libSDL3.so.0", needed=("libm.so.6", "libc.so.6"))
        return data + b"".join(_sdl_revision(release) for release in releases)

    def write_ttf(self, needed: tuple[str, ...], soname: str = "libSDL3_ttf.so.0") -> bytes:
        data: bytes = synthetic_elf(soname=soname, needed=needed)
        (self.libs / self.ttf_file).write_bytes(data)
        link = self.libs / "libSDL3_ttf.so.0"
        if not link.is_symlink():
            link.unlink(missing_ok=True)
            _symlink_or_copy(self.libs / self.ttf_file, link)
        return data

    def test_default_player_follows_the_host(self):
        self.assertEqual(stage_install.default_player_path(False).name, "nakagawa_player")
        self.assertEqual(stage_install.default_player_path(True).name, "nakagawa_player.exe")

    def test_missing_player_hint_names_make(self):
        with self.assertRaisesRegex(stage_install.InstallError,
                                    r"build it with `make player`"):
            stage_install.stage_install(self.root / "x", self.root / "absent",
                                        repo=self.repo)

    def test_integration_list_keeps_earlier_shortcuts(self):
        # #2006 review: a second run with only one shortcut flag, or staging again, must not
        # forget a shortcut an earlier run wrote outside the install folder.
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo)
        first, second = self.root / "Desktop.lnk", self.root / "Programs.lnk"
        stage_install.record_integration(dest, [first])
        stage_install.record_integration(dest, [second, first])
        marker = dest / stage_install.MARKER
        self.assertEqual(json.loads(marker.read_text(encoding="utf-8"))["integration"],
                         [str(first), str(second)])
        record = stage_install.stage_install(dest, self.player, repo=self.repo)
        self.assertEqual(record["integration"], [str(first), str(second)])
        self.assertEqual(json.loads(marker.read_text(encoding="utf-8"))["integration"],
                         [str(first), str(second)])

    def test_linux_stage_puts_the_sdl3_libraries_beside_the_player(self):
        """#306: bin/ holds libSDL3.so.0 and libSDL3_ttf.so.0, which the player's $ORIGIN run path finds, as
        regular files under their sonames, with their notices and a runtime manifest; the host's libraries stay
        the host's."""
        dest = self.root / "install"
        record = stage_install.stage_install(dest, self.player, repo=self.repo)
        bin_dir = dest / "bin"
        self.assertEqual(record["runtime_stage"], "STAGED")
        self.assertEqual(record["player"], "bin/nakagawa_player")
        self.assertIn("libSDL3.so.0", record["runtime_files"])
        self.assertIn("libSDL3_ttf.so.0", record["runtime_files"])
        self.assertFalse([name for name in record["runtime_files"] if name.lower().endswith(".dll")])
        for name in ("libSDL3.so.0", "libSDL3_ttf.so.0"):
            with self.subTest(library=name):
                self.assertTrue((bin_dir / name).is_file())
                self.assertFalse((bin_dir / name).is_symlink())
        # The soname link was followed: the staged file holds the versioned file's bytes. (A host that cannot
        # make a link stages a copy, so the link case runs on Linux and on Windows with links enabled.)
        self.assertEqual((self.libs / "libSDL3.so.0").is_symlink(), self.sdl3_is_link)
        self.assertEqual((bin_dir / "libSDL3.so.0").read_bytes(), self.sdl3_bytes)
        for host in ("libc.so.6", "libm.so.6", "libgcc_s.so.1"):
            self.assertFalse((bin_dir / host).exists(), host)
        self.assertEqual(
            sorted(p.name for p in bin_dir.iterdir() if not p.name.startswith(("THIRD_PARTY_NOTICES", "assets"))),
            ["CREDITS.md", "NOTICE.md", "RELINK.md", "SOURCE.txt", "libSDL3.so.0", "libSDL3_ttf.so.0",
             "nakagawa_player", "runtime-manifest.json"])
        manifest = stage_runtime_dlls.verify_runtime_manifest(bin_dir)
        kinds = {entry["path"]: (entry["kind"], entry["imports"]) for entry in manifest["files"]}
        self.assertEqual(kinds, {
            "libSDL3.so.0": ("runtime-library", ["libc.so.6", "libm.so.6"]),
            "libSDL3_ttf.so.0": ("runtime-library", ["libc.so.6", "libgcc_s.so.1", "libm.so.6", "libSDL3.so.0"]),
            "nakagawa_player": ("executable", ["libc.so.6", "libm.so.6", "libSDL3.so.0"]),
        })
        self.assertEqual(manifest["host_libraries"], ["libc.so.6", "libgcc_s.so.1", "libm.so.6"])
        index = json.loads((bin_dir / "THIRD_PARTY_NOTICES" / "index.json").read_text(encoding="utf-8"))
        licensed = {component.get("binary") for component in index["components"]}
        self.assertLessEqual({"nakagawa_player", "libSDL3.so.0", "libSDL3_ttf.so.0"}, licensed)
        self.assertTrue((dest / "source" / "tools" / "nk_cli.py").is_file())

    def test_linux_stage_takes_the_soname_overrides(self):
        """SDL3_SO and SDL3_TTF_SO name the exact files (the SDL3_DLL pattern); each is staged under its soname."""
        elsewhere = self.root / "elsewhere"
        elsewhere.mkdir()
        (elsewhere / self.sdl3_file).write_bytes(self.sdl3_bytes)
        ttf = synthetic_elf(soname="libSDL3_ttf.so.0", needed=("libSDL3.so.0", "libc.so.6"))
        (elsewhere / self.ttf_file).write_bytes(ttf)
        with mock.patch.dict(os.environ, {"SDL3_SO": str(elsewhere / self.sdl3_file),
                                          "SDL3_TTF_SO": str(elsewhere / self.ttf_file)}), \
                mock.patch.object(stage_runtime_dlls, "default_linux_search_dirs", return_value=[]):
            stage_install.stage_install(self.root / "install", self.player, repo=self.repo)
        bin_dir = self.root / "install" / "bin"
        self.assertEqual((bin_dir / "libSDL3_ttf.so.0").read_bytes(), ttf)
        self.assertEqual((bin_dir / "libSDL3.so.0").read_bytes(), self.sdl3_bytes)
        self.assertFalse(list(bin_dir.glob("*.so.0.*")))

    def test_linux_stage_fails_closed_on_a_library_that_resolves_to_no_file(self):
        self.write_ttf(("libSDL3.so.0", "libnkfixture-absent.so.9", "libc.so.6"))
        dest = self.root / "install"
        with self.assertRaisesRegex(
                stage_install.InstallError,
                r"INSTALL_RUNTIME_STAGE_FAILED: RUNTIME_LIBRARY_UNRESOLVED: "
                r"libnkfixture-absent\.so\.9 \(needed by libSDL3_ttf\.so\.0\)"):
            stage_install.stage_install(dest, self.player, repo=self.repo)
        self.assertFalse((dest / "bin").exists())

    def test_linux_stage_refuses_a_library_with_no_licence_record(self):
        (self.libs / "libnkfixture.so.1").write_bytes(synthetic_elf(soname="libnkfixture.so.1"))
        self.write_ttf(("libSDL3.so.0", "libnkfixture.so.1"))
        with self.assertRaisesRegex(
                stage_install.InstallError,
                r"RUNTIME_LIBRARY_LICENCE_RECORD_MISSING: libnkfixture\.so\.1 \(needed by libSDL3_ttf\.so\.0\)"):
            stage_install.stage_install(self.root / "install", self.player, repo=self.repo)

    def test_linux_stage_refuses_a_file_whose_soname_is_not_its_name(self):
        self.write_ttf(("libSDL3.so.0",), soname="libSDL3_ttf.so.1")
        with self.assertRaisesRegex(stage_install.InstallError, r"RUNTIME_LIBRARY_SONAME_MISMATCH: .*'libSDL3_ttf\.so\.1'"):
            stage_install.stage_install(self.root / "install", self.player, repo=self.repo)

    def _stage_with(self, variable: str, file: Path, message: str | None) -> None:
        """Stage with ``variable`` naming ``file``: refused with ``message`` and nothing left, or (``None``)
        staged with ``file``'s bytes under its soname."""
        dest = self.root / "install"
        with mock.patch.dict(os.environ, {variable: str(file)}):
            if message is None:
                stage_install.stage_install(dest, self.player, repo=self.repo)
                soname = "libSDL3.so.0" if variable == "SDL3_SO" else "libSDL3_ttf.so.0"
                self.assertEqual((dest / "bin" / soname).read_bytes(), file.read_bytes())
                shutil.rmtree(dest)
                return
            with self.assertRaisesRegex(stage_install.InstallError, message):
                stage_install.stage_install(dest, self.player, repo=self.repo)
        self.assertFalse((dest / "bin").exists())

    def test_linux_stage_refuses_a_library_of_another_release_than_its_record(self):
        """#306 review: the notices describe libSDL3.so.0 by its record (release, upstream revision, licence
        texts), so a libSDL3 of another release is never shipped under that notice, and an SDL3_ttf whose file
        name does not carry its release is refused."""
        other = self.root / "other"
        other.mkdir()
        record = re.escape(self.sdl3_release)
        self.assertNotEqual(self.sdl3_release, "3.4.18")
        (other / "libSDL3.so.0.4.18").write_bytes(self.sdl3_of("3.4.18"))
        self._stage_with("SDL3_SO", other / "libSDL3.so.0.4.18",
                         r"RUNTIME_LIBRARY_VERSION_MISMATCH: libSDL3\.so\.0 resolved to .*libSDL3\.so\.0\.4\.18 "
                         r"\(libSDL3\.so\.0\.4\.18\), release 3\.4\.18 read from its content \(the SDL_GetRevision "
                         r"string, SDL-<major>\.<minor>\.<micro>\), but its licence record in "
                         rf"assets/third_party_components\.json describes {record}; set SDL3_SO")
        (other / "libSDL3_ttf.so.0").write_bytes(
            synthetic_elf(soname="libSDL3_ttf.so.0", needed=("libSDL3.so.0", "libc.so.6")))
        self._stage_with("SDL3_TTF_SO", other / "libSDL3_ttf.so.0",
                         r"RUNTIME_LIBRARY_VERSION_UNKNOWN: libSDL3_ttf\.so\.0 resolved to .*, whose file "
                         r"'libSDL3_ttf\.so\.0' does not name its release .*describes 3\.2\.2, so set SDL3_TTF_SO")

    def test_linux_stage_reads_the_sdl3_release_from_its_content_not_its_name(self):
        """#306 second review: an SDL3 3.4.18 copied to a file named for the recorded release staged under a
        notice naming that release. Its own revision string decides now; a name that names a release must
        agree with it, and an SDL3 that carries no single revision string is refused."""
        other = self.root / "renamed"
        other.mkdir()
        record = re.escape(self.sdl3_release)
        self.assertNotEqual(self.sdl3_release, "3.4.18")
        renamed = other / self.sdl3_file
        unknown = (r"RUNTIME_LIBRARY_VERSION_UNKNOWN: libSDL3\.so\.0 resolved to .*, whose content carries {what} "
                   r"of the SDL_GetRevision string, SDL-<major>\.<minor>\.<micro>, so the release staged cannot be "
                   rf"read from the library itself; .*describes {record}, so set SDL3_SO")
        for label, data, message in (
                ("3.4.18 renamed to the record's file name", self.sdl3_of("3.4.18"),
                 r"RUNTIME_LIBRARY_VERSION_MISMATCH: .*, release 3\.4\.18 read from its content "),
                ("no revision string", self.sdl3_of(), unknown.format(what="none")),
                ("two revision strings", self.sdl3_of(self.sdl3_release, "3.4.18"),
                 unknown.format(what=re.escape("more than one ("
                                               + ", ".join(sorted([self.sdl3_release, "3.4.18"])) + ")"))),
                ("a revision string inside a longer name", self.sdl3_of()
                 + b"\0libSDL-" + self.sdl3_release.encode() + b"-x\0", unknown.format(what="none")),
                ("a longer release than the record's", self.sdl3_of()
                 + b"\0SDL-" + self.sdl3_release.encode() + b".1\0", unknown.format(what="none")),
                ("the record's release with a vendor note", self.sdl3_of()
                 + b"\0SDL-" + self.sdl3_release.encode() + b" (nk fixture)\0", None),
                ("the record's release", self.sdl3_of(self.sdl3_release), None)):
            with self.subTest(label):
                renamed.write_bytes(data)
                self._stage_with("SDL3_SO", renamed, message)
        # A name that names another release than the content is refused, even when the content is the record's.
        (other / "libSDL3.so.0.4.18").write_bytes(self.sdl3_bytes)
        self._stage_with("SDL3_SO", other / "libSDL3.so.0.4.18",
                         r"RUNTIME_LIBRARY_VERSION_MISMATCH: libSDL3\.so\.0 resolved to .*\(libSDL3\.so\.0\.4\.18\), "
                         rf"whose file name names release 3\.4\.18 but whose content carries {record}; set SDL3_SO")
        # A plain copy under the soname names no release; its content suffices.
        (other / "libSDL3.so.0").write_bytes(self.sdl3_bytes)
        self._stage_with("SDL3_SO", other / "libSDL3.so.0", None)

    def test_linux_stage_follows_a_chain_of_links_to_the_release_file(self):
        """#306 review mutant R2: the release a file name gives is the name of the file at the end of every
        link (libSDL3_ttf.so -> libSDL3_ttf.so.0 -> libSDL3_ttf.so.0.2.2), not the first link's target."""
        if not self.sdl3_is_link:
            self.skipTest("this host cannot make a symbolic link")
        os.symlink("libSDL3_ttf.so.0", self.libs / "libSDL3_ttf.so")
        self._stage_with("SDL3_TTF_SO", self.libs / "libSDL3_ttf.so", None)
        chain = self.root / "chain"
        chain.mkdir()
        (chain / "libSDL3.so.0.4.18").write_bytes(self.sdl3_bytes)
        os.symlink("libSDL3.so.0.4.18", chain / "libSDL3.so.0")
        os.symlink("libSDL3.so.0", chain / "libSDL3.so")
        self._stage_with("SDL3_SO", chain / "libSDL3.so",
                         r"RUNTIME_LIBRARY_VERSION_MISMATCH: libSDL3\.so\.0 resolved to .*libSDL3\.so "
                         r"\(libSDL3\.so\.0\.4\.18\), whose file name names release 3\.4\.18")

    def test_linux_stage_refuses_a_library_that_is_not_elf(self):
        (self.libs / "libSDL3_ttf.so.0").write_bytes(b"not an ELF file\n")
        with self.assertRaisesRegex(stage_install.InstallError,
                                    r"RUNTIME_LIBRARY_NOT_ELF: libSDL3_ttf\.so\.0 resolved to .*libSDL3_ttf\.so\.0"):
            stage_install.stage_install(self.root / "install", self.player, repo=self.repo)

    def test_linux_stage_names_a_root_it_cannot_resolve_and_a_missing_override(self):
        (self.libs / "libSDL3_ttf.so.0").unlink()
        with self.assertRaisesRegex(stage_install.InstallError,
                                    r"RUNTIME_LIBRARY_UNRESOLVED: libSDL3_ttf\.so\.0 could not be resolved; "
                                    r"set SDL3_TTF_SO to the exact file"):
            stage_install.stage_install(self.root / "install", self.player, repo=self.repo)
        with mock.patch.dict(os.environ, {"SDL3_SO": str(self.root / "absent" / "libSDL3.so.0")}):
            with self.assertRaisesRegex(stage_install.InstallError,
                                        r"RUNTIME_LIBRARY_UNRESOLVED: libSDL3\.so\.0 override SDL3_SO=.* does not "
                                        r"name an existing file"):
                stage_install.stage_install(self.root / "install", self.player, repo=self.repo)

    def test_restaging_replaces_a_stale_copy_and_a_link_and_refuses_a_folder(self):
        """A bin/ staged before: a copy with other bytes is replaced, a link is replaced by a regular file
        without writing through it, and a folder under a library's name is a named collision."""
        target = self.root / "bin"

        def stage():
            return stage_runtime_dlls.stage_linux_runtime_libraries(target, search_dirs=[self.libs], notices=False)

        self.assertEqual(stage(), ["libSDL3.so.0", "libSDL3_ttf.so.0"])
        (target / "libSDL3.so.0").write_bytes(b"stale")

        def interrupt(source, destination):
            Path(destination).write_bytes(b"EL")
            raise OSError("interrupted library")

        with mock.patch.object(shutil, "copyfile", interrupt), self.assertRaisesRegex(
                stage_runtime_dlls.StageError, "interrupted library"):
            stage()
        self.assertEqual((target / "libSDL3.so.0").read_bytes(), b"stale")
        self.assertEqual(list(target.glob("*.tmp")), [])
        stage()
        self.assertEqual((target / "libSDL3.so.0").read_bytes(), self.sdl3_bytes)

        decoy = self.root / "decoy.so"
        decoy.write_bytes(b"decoy")
        (target / "libSDL3.so.0").unlink()
        if _symlink_or_copy(decoy, target / "libSDL3.so.0"):
            stage()
            self.assertFalse((target / "libSDL3.so.0").is_symlink())
            self.assertEqual((target / "libSDL3.so.0").read_bytes(), self.sdl3_bytes)
            self.assertEqual(decoy.read_bytes(), b"decoy")
        (target / "libSDL3.so.0").unlink()
        (target / "libSDL3.so.0").mkdir()
        with self.assertRaisesRegex(stage_runtime_dlls.StagingCollisionError,
                                    r"libSDL3\.so\.0 staging collision: libSDL3\.so\.0 is a directory"):
            stage()

    def test_a_libcurl_beside_the_player_is_refused(self):
        """#5169: the player's $ORIGIN run path finds a libcurl in bin/ before the host's, so neither the
        manifest written at staging nor the release check (--verify-runtime-manifest) accepts one, whatever
        it holds. A closure cannot reach one either: libcurl has no licence record to stage it under."""
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo)
        bin_dir = dest / "bin"
        stage_runtime_dlls.verify_runtime_manifest(bin_dir)
        curl = synthetic_elf(soname="libcurl.so.4", needed=("libc.so.6",))
        for name, data in (("libcurl.so.4", curl), ("libcurl-gnutls.so.4", curl),
                           ("libcurl.so.4.8.0", curl), ("LIBCURL.SO.4", b"not a library")):
            with self.subTest(name=name):
                (bin_dir / name).write_bytes(data)
                for check in (stage_runtime_dlls.verify_runtime_manifest, stage_runtime_dlls.write_runtime_manifest):
                    with self.assertRaisesRegex(stage_runtime_dlls.RuntimeManifestError,
                                                rf"RUNTIME_HOST_ONLY_LIBRARY: {re.escape(name)} is in "):
                        check(bin_dir)
                (bin_dir / name).unlink()
        self._link(bin_dir / "libcurl.so.4", self.libs / self.sdl3_file)
        with self.assertRaisesRegex(stage_runtime_dlls.RuntimeManifestError, "RUNTIME_HOST_ONLY_LIBRARY"):
            stage_runtime_dlls.verify_runtime_manifest(bin_dir)
        (bin_dir / "libcurl.so.4").unlink()
        # A companion whose name only starts like the library's is another file: a notice or a
        # debug file is not a runtime binary, so both steps accept it as before.
        for name in ("libcurl.so.4.LICENSE", "libcurl.so.txt", "libcurl.so.debug", "libcurl.software"):
            with self.subTest(companion=name):
                (bin_dir / name).write_text("companion\n", encoding="utf-8")
                try:
                    stage_runtime_dlls.write_runtime_manifest(bin_dir)
                    stage_runtime_dlls.verify_runtime_manifest(bin_dir)
                finally:
                    (bin_dir / name).unlink()
        stage_runtime_dlls.verify_runtime_manifest(bin_dir)

    def test_the_manifest_records_each_elf_file_by_its_own_kind(self):
        """Verification checks an ELF entry's recorded kind against the file's DT_SONAME, refuses a kind no
        binary has, and a damaged ELF file is a named manifest error."""
        bin_dir = self.root / "install" / "bin"
        stage_install.stage_install(self.root / "install", self.player, repo=self.repo)
        manifest_path = bin_dir / stage_runtime_dlls.RUNTIME_MANIFEST_NAME
        original = manifest_path.read_bytes()
        for kind, message in (
                ("runtime-library", r"RUNTIME_MANIFEST_INVALID: nakagawa_player is recorded as runtime-library "
                                    r"but the file is executable"),
                ("plugin", r"RUNTIME_MANIFEST_INVALID: .*entry 'nakagawa_player' is not a plain \.exe, \.dll or "
                           r"ELF name of its recorded kind")):
            with self.subTest(kind=kind):
                manifest = json.loads(original)
                next(e for e in manifest["files"] if e["path"] == "nakagawa_player")["kind"] = kind
                manifest_path.write_bytes(stage_runtime_dlls._manifest_bytes(manifest))
                with self.assertRaisesRegex(stage_runtime_dlls.RuntimeManifestError, message):
                    stage_runtime_dlls.verify_runtime_manifest(bin_dir)
        manifest_path.write_bytes(original)
        stage_runtime_dlls.verify_runtime_manifest(bin_dir)

        broken = self.root / "broken"
        broken.mkdir()
        shutil.copyfile(self.player, broken / "nakagawa_player")
        (broken / "libbroken.so.1").write_bytes(synthetic_elf(soname="libbroken.so.1")[:100])
        with self.assertRaisesRegex(stage_runtime_dlls.RuntimeManifestError,
                                    r"RUNTIME_FILE_UNREADABLE: libbroken\.so\.1: .*ELF_TRUNCATED"):
            stage_runtime_dlls.build_runtime_manifest(broken, imports_of=lambda path: [])

    @unittest.skipUnless(sys.platform.startswith("linux"), "an ELF loader runs only on Linux")
    def test_the_staged_player_starts_with_only_its_origin(self):
        """Compile a library with the libSDL3.so.0 soname and an executable whose run path is $ORIGIN, stage
        them, and run the staged executable through the loader with its cache off, so only bin/ can supply
        the library."""
        loader = Path("/lib64/ld-linux-x86-64.so.2")
        gcc = shutil.which("gcc")
        if gcc is None:
            self.skipTest("TOOLCHAIN_MISSING: gcc is not on PATH")
        if not loader.is_file():
            self.skipTest("needs the x86-64 loader /lib64/ld-linux-x86-64.so.2")
        build = self.root / "build"
        build.mkdir()
        # The revision string SDL3 carries, so the stager reads the release from the compiled library's content.
        (build / "sdl.c").write_text(
            f"const char nk_fixture_revision[] = \"SDL-{self.sdl3_release}-0fixture\";\n"
            "int nk_fixture_sdl(void) { return 42; }\n", encoding="utf-8")
        (build / "main.c").write_text(
            "#include <stdio.h>\nint nk_fixture_sdl(void);\n"
            "int main(void) { printf(\"fixture %d\\n\", nk_fixture_sdl()); return 0; }\n", encoding="utf-8")
        library = build / self.sdl3_file
        subprocess.run([gcc, "-shared", "-fPIC", "-Wl,-soname,libSDL3.so.0", "-o", str(library),
                        str(build / "sdl.c")], check=True, capture_output=True)
        os.symlink(library.name, build / "libSDL3.so.0")
        player = build / "nakagawa_player"
        subprocess.run([gcc, "-o", str(player), str(build / "main.c"), str(build / "libSDL3.so.0"),
                        "-Wl,-rpath,$ORIGIN", "-Wl,--enable-new-dtags"], check=True, capture_output=True)
        dest = self.root / "install"
        with mock.patch.object(stage_runtime_dlls, "default_linux_search_dirs", return_value=[build]):
            stage_install.stage_install(dest, player, repo=self.repo, stage_dlls=lambda target: (
                stage_runtime_dlls.stage_linux_runtime_libraries(
                    target, roots=["libSDL3.so.0"], include_ui_fonts=True, repo_root=self.repo,
                    runtime_manifest=True)))
        result = subprocess.run([str(loader), "--inhibit-cache", str(dest / "bin" / "nakagawa_player")],
                                capture_output=True, text=True, env={"PATH": os.environ.get("PATH", "")})
        self.assertEqual((result.returncode, result.stdout), (0, "fixture 42\n"), result.stderr)
        stage_runtime_dlls.verify_runtime_manifest(dest / "bin")

    def test_linux_install_carries_the_launcher_fonts_music_and_redump_list(self):
        """The player reads its UI fonts from beside itself; without them the launcher is unavailable."""
        dest = self.root / "install"
        record = stage_install.stage_install(dest, self.player, repo=self.repo)
        fonts = sorted(path.relative_to(self.repo / "assets" / "fonts" / "ui").as_posix()
                       for path in (self.repo / "assets" / "fonts" / "ui").rglob("*") if path.is_file())
        self.assertTrue(fonts)
        for font in fonts:
            self.assertTrue((dest / "bin" / "assets" / "fonts" / "ui" / font).is_file(), font)
        self.assertTrue((dest / "bin" / stage_runtime_dlls.LAUNCHER_MUSIC_TRACK).is_file())
        self.assertTrue((dest / "bin" / "assets" / "redump" / "redump-psp.zip").is_file())
        self.assertIn("assets/redump/redump-psp.zip", record["runtime_files"])
        self.assertIn(stage_runtime_dlls.LAUNCHER_MUSIC_TRACK.as_posix(), record["runtime_files"])
        # The marker it writes still passes the uninstall checks.
        self.assertIn(dest.resolve() / "bin", stage_install.plan_uninstall(dest)["remove"])

    def test_desktop_entry_is_a_parsable_ini_with_quoted_exec(self):
        dest = self.root / "Nakagawa Recomp"
        stage_install.stage_install(dest, self.player, repo=self.repo)
        entry, icon = stage_install.write_desktop_entry(dest)
        self.assertEqual(entry, self.data / "applications" / "nakagawa-recomp.desktop")
        parser = configparser.ConfigParser(interpolation=None)
        parser.optionxform = str
        parser.read_string(entry.read_text(encoding="utf-8"))
        self.assertEqual(dict(parser["Desktop Entry"]), desktop_entry_section(entry))
        section = desktop_entry_section(entry)
        player = str((dest / "bin" / "nakagawa_player").resolve())
        self.assertEqual(section["Type"], "Application")
        self.assertEqual(desktop_exec_words(section["Exec"]), [player])
        self.assertEqual(desktop_string(section["TryExec"]), player)
        self.assertTrue(Path(desktop_string(section["TryExec"])).is_file())
        self.assertEqual(Path(desktop_string(section["Path"])), (dest / "bin").resolve())
        self.assertEqual(Path(desktop_string(section["Icon"])), icon)
        self.assertTrue(icon.is_file())
        # #2006: the window class SDL gives the launcher and the game, so the desktop puts
        # their windows under this entry.
        self.assertEqual(section["StartupWMClass"], "nakagawa-recomp")

    def test_desktop_shortcut_starts_the_player_selected_on_the_command_line(self):
        dest = self.root / "custom install"
        player = self.root / "custom-player"
        # The Linux install stages the player's libraries and its runtime manifest (#306), which
        # takes an ELF executable, so the player is the fixture's ELF under another name.
        player.write_bytes(self.player.read_bytes())
        real_stage = stage_install.stage_install

        def stage_with_fixture(target, source, **kwargs):
            return real_stage(target, source, repo=self.repo, **kwargs)

        with mock.patch.object(stage_install, "stage_install", side_effect=stage_with_fixture), \
                contextlib.redirect_stdout(io.StringIO()):
            status = stage_install.main(["--dest", str(dest), "--player", str(player),
                                         "--desktop-shortcut"])
        self.assertEqual(status, 0)
        staged = (dest / "bin" / "custom-player").resolve()
        self.assertTrue(staged.is_file())
        entry = self.data / "applications" / stage_install.DESKTOP_ENTRY_NAME
        section = desktop_entry_section(entry)
        self.assertEqual(desktop_exec_words(section["Exec"]), [str(staged)])
        self.assertEqual(desktop_string(section["TryExec"]), str(staged))

    def test_a_player_name_with_a_line_break_is_refused_before_staging(self):
        """A line break would end the Exec and TryExec keys early: refuse it, stage nothing."""
        dest = self.root / "custom install"
        player = self.root / "custom\nplayer"
        if os.name != "nt":  # Windows file names cannot hold a line break; the refusal comes first.
            player.write_bytes(b"player")
        real_stage = stage_install.stage_install
        staged = []

        def stage_with_fixture(target, source, **kwargs):
            staged.append(source)
            return real_stage(target, source, repo=self.repo, **kwargs)

        err = io.StringIO()
        with mock.patch.object(stage_install, "stage_install", side_effect=stage_with_fixture), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
            status = stage_install.main(["--dest", str(dest), "--player", str(player),
                                         "--desktop-shortcut"])
        self.assertEqual(status, 1)
        self.assertIn("INSTALL_DESKTOP_ENTRY_LINE_BREAK", err.getvalue())
        self.assertIn("player name", err.getvalue())
        self.assertEqual(staged, [])
        self.assertFalse(dest.exists())
        self.assertFalse((self.data / "applications" / stage_install.DESKTOP_ENTRY_NAME).exists())

    def test_the_entry_writer_refuses_a_line_break_in_any_value(self):
        dest = self.root / "install"
        for kwargs in ({"player_name": "a\rb"}, {"arguments": "--x\n--y"}):
            with self.subTest(**kwargs), self.assertRaisesRegex(
                    stage_install.InstallError, "INSTALL_DESKTOP_ENTRY_LINE_BREAK"):
                stage_install.write_desktop_entry(dest, **kwargs)
        with self.assertRaisesRegex(stage_install.InstallError, "install folder"):
            stage_install.write_desktop_entry(self.root / "in\nstall")
        self.assertFalse((self.data / "applications").exists())

    def _unpacked_archive(self, name: str = "nakagawa-recomp-0.1.0-linux-x64", player: str = "nakagawa_player") -> Path:
        """A folder as the release archive unpacks: bin/ with the player, no marker, no Git checkout."""
        dest = self.root / name
        (dest / "bin").mkdir(parents=True)
        (dest / "bin" / player).write_bytes(self.player.read_bytes())
        (dest / "source").mkdir()
        return Path(dest)

    def _run_main(self, *arguments: str) -> tuple[int, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = stage_install.main(list(arguments))
        return status, out.getvalue(), err.getvalue()

    def _entry(self) -> Path:
        return Path(self.data, "applications", str(stage_install.DESKTOP_ENTRY_NAME))

    def _icon(self) -> Path:
        return Path(self.data, "icons", "hicolor", "256x256", "apps", str(stage_install.DESKTOP_ICON_NAME))

    def test_an_unpacked_archive_gets_its_desktop_entry_without_git_or_staging(self):
        """#4054: the archive's source/ is no checkout, so the step must not stage or ask Git."""
        dest = self._unpacked_archive()
        before = sorted(path.relative_to(dest).as_posix() for path in dest.rglob("*"))
        refuse = AssertionError("the entry step must not stage or run Git")
        with mock.patch.object(stage_install, "_git", side_effect=refuse), \
                mock.patch.object(stage_install, "stage_install", side_effect=refuse), \
                mock.patch.object(stage_install, "export_source", side_effect=refuse):
            status, out, err = self._run_main("--dest", str(dest), "--add-desktop-entry", "--arguments=--fullscreen")
        self.assertEqual((status, err), (0, ""))
        self.assertIn(f"stage_install: desktop entry {self._entry()}", out)
        player = (dest / "bin" / "nakagawa_player").resolve()
        self.assertEqual(stage_install.desktop_entry_player(self._entry()), player)
        text = self._entry().read_text(encoding="utf-8")
        self.assertIn(" --fullscreen\n", text)
        self.assertTrue(self._icon().is_file())
        # Nothing was added to the unpacked folder: no marker, no staging leftovers.
        self.assertEqual(sorted(path.relative_to(dest).as_posix() for path in dest.rglob("*")), before)

    def test_the_entry_step_takes_the_players_file_name_and_refuses_a_folder_without_one(self):
        dest = self._unpacked_archive(player="custom-player")
        status, _out, err = self._run_main("--dest", str(dest), "--add-desktop-entry")
        self.assertEqual(status, 1)
        self.assertIn("INSTALL_PLAYER_MISSING", err)
        self.assertIn(str((dest / "bin" / "nakagawa_player").resolve()), err)
        self.assertFalse(self._entry().exists())
        self.assertFalse(self._icon().exists())
        status, _out, err = self._run_main("--dest", str(dest), "--add-desktop-entry",
                                           "--player", "anywhere/custom-player")
        self.assertEqual((status, err), (0, ""))
        self.assertEqual(stage_install.desktop_entry_player(self._entry()),
                         (dest / "bin" / "custom-player").resolve())

    def test_another_live_copys_entry_is_not_taken_over_and_a_moved_folders_is_replaced(self):
        first = self._unpacked_archive("first")
        second = self._unpacked_archive("second")
        self.assertEqual(self._run_main("--dest", str(first), "--add-desktop-entry")[0], 0)
        original = self._entry().read_bytes()
        status, _out, err = self._run_main("--dest", str(second), "--add-desktop-entry")
        self.assertEqual(status, 1)
        self.assertIn("INSTALL_DESKTOP_ENTRY_OTHER_COPY", err)
        self.assertIn(str((first / "bin" / "nakagawa_player").resolve()), err)
        self.assertEqual(self._entry().read_bytes(), original)
        # The same folder again is not another copy.
        self.assertEqual(self._run_main("--dest", str(first), "--add-desktop-entry")[0], 0)
        # Moved: the entry's player is gone, so the folder's new place takes the entry.
        moved = self.root / "moved"
        first.rename(moved)
        self.assertEqual(self._run_main("--dest", str(moved), "--add-desktop-entry")[0], 0)
        self.assertEqual(stage_install.desktop_entry_player(self._entry()),
                         (moved / "bin" / "nakagawa_player").resolve())

    def _stage_main(self, dest: Path, *flags: str) -> tuple[int, str, str]:
        """``--dest <dest>`` through main() from the fixture repository."""
        real_stage = stage_install.stage_install

        def stage_with_fixture(target, source, **kwargs):
            return real_stage(target, source, repo=self.repo, **kwargs)

        with mock.patch.object(stage_install, "stage_install", side_effect=stage_with_fixture):
            return self._run_main("--dest", str(dest), "--player", str(self.player), *flags)

    def test_uninstalling_one_copy_leaves_the_entry_of_another(self):
        """#5962: A, then B, whose install writes the same entry name; A's uninstall took B's entry."""
        first, second = self.root / "A", self.root / "B"
        self.assertEqual(self._stage_main(first, "--desktop-shortcut")[0], 0)
        original = self._entry().read_bytes()
        # While A is there and has the entry, B doesn't take it, and is not staged either.
        status, _out, err = self._stage_main(second, "--desktop-shortcut")
        self.assertEqual(status, 1)
        self.assertIn("INSTALL_DESKTOP_ENTRY_OTHER_COPY", err)
        self.assertEqual(self._entry().read_bytes(), original)
        self.assertFalse(second.exists())
        # The user deletes A's entry by hand, or an earlier version let B take it: A's marker still lists it.
        self._entry().unlink()
        self.assertEqual(self._stage_main(second, "--desktop-shortcut")[0], 0)
        entry, icon = self._entry().read_bytes(), self._icon().read_bytes()
        summary = stage_install.uninstall(first)
        self.assertFalse(first.exists())
        self.assertEqual(self._entry().read_bytes(), entry)
        self.assertEqual(self._icon().read_bytes(), icon)
        self.assertEqual(summary["removed_integration"], [])
        self.assertEqual(summary["skipped_integration"], [str(self._entry()), str(self._icon())])
        # B's own uninstall still removes both.
        summary = stage_install.uninstall(second)
        self.assertEqual(summary["removed_integration"], [str(self._entry()), str(self._icon())])
        self.assertFalse(self._entry().exists() or self._icon().exists())

    def test_uninstalling_a_renamed_program_removes_its_entry(self):
        """#5962: a build with its own name writes an entry of that name, which an uninstall run with the
        default name skipped. The player's file name doesn't matter either."""
        dest = self.root / "install"
        self.player = self.player.rename(self.root / "example-player")
        with mock.patch.object(stage_install, "DESKTOP_ENTRY_NAME", "example-fork.desktop"), \
                mock.patch.object(stage_install, "DESKTOP_ICON_NAME", "example-fork.png"):
            self.assertEqual(self._stage_main(dest, "--desktop-shortcut")[0], 0)
        entry = self._entry().with_name("example-fork.desktop")
        icon = self._icon().with_name("example-fork.png")
        self.assertEqual(stage_install.desktop_entry_player(entry), dest.resolve() / "bin" / "example-player")
        self.assertTrue(icon.is_file())
        summary = stage_install.uninstall(dest)
        self.assertEqual(summary["removed_integration"], [str(entry), str(icon)])
        self.assertFalse(entry.exists() or icon.exists())

    def test_an_install_of_v0_0_4_uninstalls_with_its_entry_and_icon(self):
        """v0.0.4 recorded the same paths and wrote nakagawa_player in the entry whatever the player's name."""
        dest = self.root / "install"
        self.player = self.player.rename(self.root / "example-player")
        self.assertEqual(self._stage_main(dest)[0], 0)
        bin_dir = dest.resolve() / "bin"
        escape = stage_install._entry_string  # changes nothing in a Linux path like this one
        for path in (self._entry(), self._icon()):
            path.parent.mkdir(parents=True)
        self._entry().write_text(
            "[Desktop Entry]\nType=Application\nName=Nakagawa Recomp\nComment=Nakagawa Recomp player\n"
            f'Exec="{bin_dir}/nakagawa_player"\nTryExec={escape(str(bin_dir / "nakagawa_player"))}\nPath={escape(str(bin_dir))}\n'
            f"Icon={self._icon()}\nStartupWMClass=nakagawa-recomp\nTerminal=false\nCategories=Game;\n",
            encoding="utf-8")
        self._icon().write_bytes(b"icon")
        stage_install.record_integration(dest, [self._entry(), self._icon()])
        summary = stage_install.uninstall(dest)
        self.assertEqual(summary["removed_integration"], [str(self._entry()), str(self._icon())])
        self.assertEqual(summary["skipped_integration"], [])
        self.assertFalse(dest.exists() or self._entry().exists() or self._icon().exists())

    def test_an_icon_goes_when_its_entry_was_deleted_by_hand_and_an_edited_marker_deletes_no_picture(self):
        dest = self.root / "install"
        self.assertEqual(self._stage_main(dest, "--desktop-shortcut")[0], 0)
        self._entry().unlink()
        pictures = [self._icon().with_name("another-program.png"), self.root / stage_install.DESKTOP_ICON_NAME]
        for picture in pictures:
            picture.write_bytes(b"picture")
        stage_install.record_integration(dest, pictures)
        summary = stage_install.uninstall(dest)
        self.assertEqual(summary["removed_integration"], [str(self._icon())])
        self.assertEqual(summary["skipped_integration"], [str(picture) for picture in pictures])
        self.assertTrue(all(picture.is_file() for picture in pictures))

    def test_a_users_own_entry_stops_an_install_before_it_changes_anything(self):
        """#5962: --desktop-shortcut replaced any entry of the name, and --add-desktop-entry one that names
        its program without a folder."""
        dest = self.root / "install"
        self.assertEqual(self._stage_main(dest)[0], 0)
        before = self._tree(dest)
        self._entry().parent.mkdir(parents=True)
        tool = self.root / "mine" / "bin" / "tool"  # still there, but no copy of this program
        tool.parent.mkdir(parents=True)
        tool.write_bytes(b"tool")
        head = "[Desktop Entry]\nType=Application\nName=Mine\nExec=nakagawa_player --fullscreen\n"
        for name, tail in {"no TryExec": "", "no folder": "TryExec=nakagawa_player\n",
                           "a relative folder": f"TryExec={Path('bin', 'nakagawa_player')}\nPath=bin\n",
                           "a program of another folder": f"TryExec={tool}\n",
                           "a program that is gone": f"TryExec={self.root / 'gone' / 'nakagawa_player'}\n"}.items():
            for flag in ("--desktop-shortcut", "--start-menu-shortcut", "--add-desktop-entry"):
                with self.subTest(entry=name, flag=flag):
                    self._entry().write_text(head + tail, encoding="utf-8")
                    status, _out, err = self._stage_main(dest, flag)
                    self.assertEqual(status, 1)
                    self.assertIn(f"INSTALL_DESKTOP_ENTRY_NOT_OURS: {self._entry()} ", err)
                    self.assertEqual(self._entry().read_text(encoding="utf-8"), head + tail)
                    self.assertFalse(self._icon().exists())
                    self.assertEqual(self._tree(dest), before)

    def test_an_update_that_fails_at_any_step_leaves_the_old_copy_whole(self):
        """#5962: bin/ was final before source/ was tried, so the new player stayed beside the old source, and
        after a renamed player the menu entry started a file that was gone."""
        dest = self.root / "install"
        self.assertEqual(self._stage_main(dest, "--desktop-shortcut")[0], 0)
        old_player = dest.resolve() / "bin" / self.player.name
        (dest / "bin" / "data").mkdir()
        (dest / "bin" / "data" / "save.sav").write_bytes(b"save")
        (dest / "bin" / "portable.txt").write_bytes(b"")
        (dest / "nakagawa.ico").write_bytes(b"previous icon")
        before, entry = self._tree(dest), self._entry().read_bytes()
        self.player = self.player.rename(self.root / "example-player")
        player_v2 = self.player.read_bytes() + b"v2"
        self.player.write_bytes(player_v2)
        (self.repo / "tools" / "nk_cli.py").write_text("print('v2')\n", encoding="utf-8")
        subprocess.run(["git", "-C", str(self.repo), "commit", "-q", "-a", "-m", "v2"], check=True,
                       env=_fixture_git_env(), capture_output=True)
        steps = {
            "bin to bin.old": lambda source, target: (source.name, target.name) == ("bin", "bin.old"),
            "new bin": lambda source, target: _staged(source) and target.name == "bin",
            "source to source.old": lambda source, target: (source.name, target.name) == ("source", "source.old"),
            "new source": lambda source, target: _staged(source) and target.name == "source",
            "data": lambda source, target: source.name == "data" and target.parent.name == "bin",
            "portable.txt": lambda source, target: source.name == "portable.txt" and target.parent.name == "bin",
            "icon": lambda source, target: _staged(source) and target.name == "nakagawa.ico",
            "marker": lambda source, target: _staged(source) and target.name == stage_install.MARKER,
            "icon to backup": lambda source, target: target.name == "nakagawa.ico.old",
        }
        for name, blocked in steps.items():
            with self.subTest(step=name):
                with _failing_moves(blocked):
                    status, _out, err = self._stage_main(dest, "--desktop-shortcut")
                self.assertEqual(status, 1)
                self.assertIn("INSTALL_IN_USE", err)
                self.assertIn("The old one is still there.", err)
                after = self._tree(dest)  # megabytes: name what differs, never print it
                self.assertEqual([path for path in sorted(before.keys() | after.keys())
                                  if before.get(path) != after.get(path)], [])
                self.assertEqual(self._entry().read_bytes(), entry)
                self.assertEqual(stage_install.desktop_entry_player(self._entry()), old_player)
                self.assertEqual([path.name for path in dest.iterdir() if path.name.startswith(".staging")
                                  or path.name.endswith(".old")], [])
        self.assertEqual(self._stage_main(dest, "--desktop-shortcut")[0], 0)
        self.assertEqual((dest / "bin" / "example-player").read_bytes(), player_v2)
        self.assertEqual((dest / "nakagawa.ico").read_bytes(), stage_install.app_icon())
        self.assertFalse((dest / "nakagawa.ico.old").exists())
        self.assertEqual((dest / "source" / "tools" / "nk_cli.py").read_text(encoding="utf-8"), "print('v2')\n")
        self.assertEqual((dest / "bin" / "data" / "save.sav").read_bytes(), b"save")
        self.assertFalse((dest / "bin.old").exists() or (dest / "source.old").exists())

    def test_a_percent_sign_is_refused_before_the_old_copy_is_touched(self):
        """#5962: the refusal came from the entry writer, after bin/ and source/ were replaced."""
        dest = self.root / "100% games"
        status, _out, err = self._stage_main(dest, "--desktop-shortcut")
        self.assertEqual(status, 1)
        self.assertIn("INSTALL_DESKTOP_ENTRY_PERCENT", err)
        self.assertFalse(dest.exists())
        # Without an entry the folder is fine, and a refused update leaves that copy as it was.
        self.assertEqual(self._stage_main(dest)[0], 0)
        before = self._tree(dest)
        self.assertIn("INSTALL_DESKTOP_ENTRY_PERCENT", self._stage_main(dest, "--desktop-shortcut")[2])
        self.assertEqual(self._tree(dest), before)

    def test_remove_desktop_entry_removes_only_this_folders_entry(self):
        first = self._unpacked_archive("first")
        second = self._unpacked_archive("second")
        status, out, err = self._run_main("--dest", str(first), "--remove-desktop-entry")
        self.assertEqual((status, err), (0, ""))
        self.assertIn("no desktop entry to remove", out)
        self.assertEqual(self._run_main("--dest", str(first), "--add-desktop-entry")[0], 0)
        status, _out, err = self._run_main("--dest", str(second), "--remove-desktop-entry")
        self.assertEqual(status, 1)
        self.assertIn("INSTALL_DESKTOP_ENTRY_NOT_THIS_COPY", err)
        self.assertTrue(self._entry().is_file())
        self.assertTrue(self._icon().is_file())
        status, out, err = self._run_main("--dest", str(first), "--remove-desktop-entry")
        self.assertEqual((status, err), (0, ""))
        self.assertFalse(self._entry().exists())
        self.assertFalse(self._icon().exists())
        self.assertIn(f"stage_install: removed {self._entry()}", out)
        # An entry this tool cannot read a player from is nobody's to remove.
        self._entry().write_text("[Desktop Entry]\nType=Application\n", encoding="utf-8")
        status, _out, err = self._run_main("--dest", str(first), "--remove-desktop-entry")
        self.assertEqual(status, 1)
        self.assertIn("INSTALL_DESKTOP_ENTRY_NOT_THIS_COPY", err)
        self.assertTrue(self._entry().is_file())

    def test_a_staged_install_records_and_forgets_an_entry_added_later(self):
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo)
        self.assertEqual(self._run_main("--dest", str(dest), "--add-desktop-entry")[0], 0)
        marker = json.loads((dest / stage_install.MARKER).read_text(encoding="utf-8"))
        self.assertEqual(marker["integration"], [str(self._entry()), str(self._icon())])
        self.assertEqual(self._run_main("--dest", str(dest), "--remove-desktop-entry")[0], 0)
        marker = json.loads((dest / stage_install.MARKER).read_text(encoding="utf-8"))
        self.assertEqual(marker["integration"], [])
        self.assertFalse(self._entry().exists())

    def test_the_entry_steps_go_with_no_other_mode_and_are_refused_on_windows(self):
        dest = self._unpacked_archive()
        for extra in (["--desktop-shortcut"], ["--uninstall"], ["--remove-desktop-entry"],
                      ["--portable-tar", str(self.root / "x.tar.gz")]):
            with self.subTest(extra=extra), self.assertRaises(SystemExit), \
                    contextlib.redirect_stderr(io.StringIO()):
                stage_install.main(["--dest", str(dest), "--add-desktop-entry", *extra])
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            stage_install.main(["--add-desktop-entry"])
        with mock.patch.object(stage_install, "IS_WINDOWS", True):
            for flag in ("--add-desktop-entry", "--remove-desktop-entry"):
                status, _out, err = self._run_main("--dest", str(dest), flag)
                self.assertEqual(status, 1)
                self.assertIn("INSTALL_DESKTOP_ENTRY_UNSUPPORTED", err)
        self.assertFalse(self._entry().exists())

    def test_a_restage_with_another_player_name_does_not_leave_a_dead_entry(self):
        """#3921: the recorded entry would keep starting the player file the restage removes."""
        dest = self.root / "install"
        players = {}
        for name in ("custom-a", "custom-b"):
            players[name] = self.root / name
            players[name].write_bytes(self.player.read_bytes())
        real_stage = stage_install.stage_install

        def stage_with_fixture(target, source, **kwargs):
            return real_stage(target, source, repo=self.repo, **kwargs)

        with mock.patch.object(stage_install, "stage_install", side_effect=stage_with_fixture):
            status, _out, err = self._run_main("--dest", str(dest), "--player", str(players["custom-a"]),
                                               "--desktop-shortcut")
            self.assertEqual((status, err.count("FAIL")), (0, 0))
            first = (dest / "bin" / "custom-a").resolve()
            self.assertEqual(stage_install.desktop_entry_player(self._entry()), first)
            # The same name again, without the flag, is today's behaviour: staged, entry kept.
            status, _out, _err = self._run_main("--dest", str(dest), "--player", str(players["custom-a"]))
            self.assertEqual(status, 0)
            # Another name without the flag: refused before bin/ is replaced.
            status, _out, err = self._run_main("--dest", str(dest), "--player", str(players["custom-b"]))
            self.assertEqual(status, 1)
            self.assertIn("INSTALL_DESKTOP_ENTRY_STALE", err)
            self.assertIn("--desktop-shortcut", err)
            self.assertTrue(first.is_file())
            self.assertFalse((dest / "bin" / "custom-b").exists())
            self.assertEqual(stage_install.desktop_entry_player(self._entry()), first)
            # With the flag the entry follows the new player.
            status, _out, _err = self._run_main("--dest", str(dest), "--player", str(players["custom-b"]),
                                                "--desktop-shortcut")
            self.assertEqual(status, 0)
            second = (dest / "bin" / "custom-b").resolve()
            self.assertEqual(stage_install.desktop_entry_player(self._entry()), second)
            self.assertTrue(second.is_file())
            self.assertFalse(first.exists())
            # An entry the user deleted holds nothing back.
            self._entry().unlink()
            status, _out, _err = self._run_main("--dest", str(dest), "--player", str(players["custom-a"]))
            self.assertEqual(status, 0)

    def _link(self, link: Path, target: Path, *, folder: bool = False) -> None:
        link.parent.mkdir(parents=True, exist_ok=True)
        try:
            os.symlink(target, link, target_is_directory=folder)
        except (OSError, NotImplementedError) as exc:
            self.skipTest(f"this host cannot make a symbolic link: {exc}")

    def _tree(self, top: Path) -> dict[str, bytes | str]:
        """Every file and link under ``top``: a file's bytes, a link's target."""
        found: dict[str, bytes | str] = {}
        for path in sorted(top.rglob("*")):
            name = path.relative_to(top).as_posix()
            if path.is_symlink():
                found[name] = "-> " + os.readlink(path)
            elif path.is_file():
                found[name] = path.read_bytes()
        return found

    def test_a_link_at_the_entry_or_the_icon_is_refused_and_its_target_is_untouched(self):
        """Review of #4078: the write followed a link and replaced another program's file."""
        dest = self._unpacked_archive()
        other = self.root / "other program"
        other.mkdir()
        foreign_entry = other / "other.desktop"
        foreign_entry.write_text("[Desktop Entry]\nType=Application\nName=Other\nExec=other\n", encoding="utf-8")
        foreign_icon = other / "other.png"
        foreign_icon.write_bytes(b"another program's picture")
        cases = {
            "entry": lambda: self._link(self._entry(), foreign_entry),
            "icon": lambda: self._link(self._icon(), foreign_icon),
            "dangling entry": lambda: self._link(self._entry(), other / "absent.desktop"),
            "applications folder": lambda: self._link(self._entry().parent, other, folder=True),
            "icon size folder": lambda: self._link(self._icon().parent.parent, other, folder=True),
        }
        for name, make in cases.items():
            with self.subTest(link=name):
                data = self.root / f"xdg {name}"
                self.data = data
                with mock.patch.dict(os.environ, {"XDG_DATA_HOME": str(data)}):
                    make()
                    before = (self._tree(data), self._tree(other))
                    for arguments in (("--add-desktop-entry",), ("--remove-desktop-entry",)):
                        if name == "icon" and arguments == ("--remove-desktop-entry",):
                            continue  # no entry there: nothing to remove
                        status, _out, err = self._run_main("--dest", str(dest), *arguments)
                        if arguments == ("--remove-desktop-entry",) and "folder" in name:
                            # Nothing of ours is behind the linked folder: nothing to remove.
                            self.assertEqual((status, err), (0, ""))
                            self.assertEqual((self._tree(data), self._tree(other)), before)
                            continue
                        if arguments == ("--remove-desktop-entry",):
                            # A link at the entry's own name starts no player of this folder.
                            self.assertIn("INSTALL_DESKTOP_ENTRY_NOT_THIS_COPY", err)
                        else:
                            self.assertIn("INSTALL_DESKTOP_ENTRY_LINK", err)
                        self.assertEqual(status, 1)
                        self.assertEqual((self._tree(data), self._tree(other)), before)
                    # The staging route shares the writer.
                    with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_DESKTOP_ENTRY_LINK"):
                        stage_install.write_desktop_entry(dest)
                    self.assertEqual((self._tree(data), self._tree(other)), before)

    def test_removing_through_a_link_that_names_this_copy_leaves_the_target(self):
        dest = self._unpacked_archive()
        self.assertEqual(self._run_main("--dest", str(dest), "--add-desktop-entry")[0], 0)
        kept = self.root / "kept.desktop"
        kept.write_bytes(self._entry().read_bytes())
        self._entry().unlink()
        self._link(self._entry(), kept)
        status, _out, err = self._run_main("--dest", str(dest), "--remove-desktop-entry")
        self.assertEqual((status, err), (0, ""))
        self.assertFalse(self._entry().is_symlink())
        self.assertTrue(kept.is_file())

    def test_removing_behind_a_linked_folder_is_refused_and_the_writer_checks_for_itself(self):
        dest = self._unpacked_archive()
        self.assertEqual(self._run_main("--dest", str(dest), "--add-desktop-entry")[0], 0)
        # The applications folder becomes a link to a folder that holds this copy's entry.
        elsewhere = self.root / "elsewhere"
        self._entry().parent.rename(elsewhere)
        self._link(self._entry().parent, elsewhere, folder=True)
        before = self._tree(elsewhere)
        status, _out, err = self._run_main("--dest", str(dest), "--remove-desktop-entry")
        self.assertEqual(status, 1)
        self.assertIn("INSTALL_DESKTOP_ENTRY_LINK", err)
        self.assertEqual(self._tree(elsewhere), before)
        self.assertTrue(self._icon().is_file())
        # The writer refuses a link on its own, whoever calls it.
        victim = self.root / "victim.txt"
        victim.write_bytes(b"another program's file")
        link = Path(self.data, "icons", "linked.png")
        self._link(link, victim)
        with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_DESKTOP_ENTRY_LINK"):
            stage_install._write_entry_file(Path(self.data), link, b"new bytes")
        self.assertEqual(victim.read_bytes(), b"another program's file")
        self.assertTrue(link.is_symlink())

    @unittest.skipUnless(stage_install.ENTRY_FOLDER_HANDLES,
                         "this host opens no folder relative to another, so the write goes by path")
    def test_a_folder_swapped_for_a_link_after_the_check_gets_nothing(self):
        """#4348: the link check and the write were separate steps on paths.

        The seam runs the real check, then swaps a folder on the way for a link to a folder outside
        the data folder, as another process of the same user could between the two steps.
        """
        outside = self.root / "outside"
        outside.mkdir()
        real_check = stage_install._refuse_entry_links
        cases = {
            # The folder exists at the check and is renamed away, a link taking its name.
            "existing applications folder": (lambda: self._entry().parent.mkdir(parents=True),
                                             lambda: self._entry().parent.rename(self.root / "moved")),
            # The folder is missing at the check and a link appears before it is made.
            "missing applications folder": (lambda: Path(self.data).mkdir(parents=True), lambda: None),
            "icon size folder": (lambda: self._icon().parent.mkdir(parents=True),
                                 lambda: shutil.rmtree(self._icon().parent.parent)),
        }
        for name, (prepare, clear) in cases.items():
            with self.subTest(folder=name):
                self.data = self.root / f"xdg {name}"
                target = self._icon() if name.startswith("icon") else self._entry()
                swapped = target.parent.parent if name.startswith("icon") else target.parent
                prepare()

                def check_then_swap(base: Path, path: Path, clear=clear, swapped=swapped) -> None:
                    real_check(base, path)
                    clear()
                    self._link(swapped, outside, folder=True)

                with mock.patch.object(stage_install, "_refuse_entry_links", side_effect=check_then_swap), \
                        self.assertRaisesRegex(stage_install.InstallError, "INSTALL_DESKTOP_ENTRY_LINK"):
                    stage_install._write_entry_file(Path(self.data), target, b"[Desktop Entry]\n")
                self.assertEqual(self._tree(outside), {})
                self.assertTrue(swapped.is_symlink())
                swapped.unlink()

    def test_the_entry_is_replaced_whole_and_leaves_no_temporary_file(self):
        dest = self._unpacked_archive()
        self.assertEqual(self._run_main("--dest", str(dest), "--add-desktop-entry")[0], 0)
        first = self._entry().read_bytes()
        real_replace = os.replace
        seen: list[tuple[int, str]] = []

        def replace(source, target, *, src_dir_fd=None, dst_dir_fd=None):
            # The new bytes are complete in the same folder before the name changes hands.
            self.assertEqual(src_dir_fd, dst_dir_fd)
            if dst_dir_fd is None:
                self.assertEqual(Path(source).parent, Path(target).parent)
                seen.append((Path(target).parent.stat().st_ino, Path(target).name))
                old = Path(target).read_bytes() if Path(target).name.endswith(".desktop") else first
            else:
                self.assertEqual(Path(target).name, target)
                seen.append((os.fstat(dst_dir_fd).st_ino, target))
                if target.endswith(".desktop"):
                    with os.fdopen(os.open(target, os.O_RDONLY, dir_fd=dst_dir_fd), "rb") as stream:
                        old = stream.read()
                else:
                    old = first
            self.assertEqual(old, first)
            return real_replace(source, target, src_dir_fd=src_dir_fd, dst_dir_fd=dst_dir_fd)

        with mock.patch.object(stage_install.os, "replace", side_effect=replace):
            self.assertEqual(self._run_main("--dest", str(dest), "--add-desktop-entry",
                                            "--arguments=--fullscreen")[0], 0)
        self.assertEqual(seen, [(self._icon().parent.stat().st_ino, self._icon().name),
                                (self._entry().parent.stat().st_ino, self._entry().name)])
        self.assertNotEqual(self._entry().read_bytes(), first)
        for folder in (self._entry().parent, self._icon().parent):
            self.assertEqual([path.name for path in folder.iterdir() if path.name.endswith(".tmp")], [])
        # A write that fails keeps the old entry and leaves nothing behind.
        current = self._entry().read_bytes()
        with mock.patch.object(stage_install.os, "replace", side_effect=OSError("disk")), \
                self.assertRaises(OSError):
            stage_install.write_desktop_entry(dest)
        self.assertEqual(self._entry().read_bytes(), current)
        self.assertEqual([path.name for path in self._entry().parent.iterdir()], [self._entry().name])

    def test_an_entry_this_tool_did_not_write_is_not_replaced(self):
        dest = self._unpacked_archive()
        self._entry().parent.mkdir(parents=True)
        foreign = "[Desktop Entry]\nType=Application\nName=Something else\nExec=else\n"
        self._entry().write_text(foreign, encoding="utf-8")
        status, _out, err = self._run_main("--dest", str(dest), "--add-desktop-entry")
        self.assertEqual(status, 1)
        self.assertIn("INSTALL_DESKTOP_ENTRY_NOT_OURS", err)
        self.assertEqual(self._entry().read_text(encoding="utf-8"), foreign)
        self.assertFalse(self._icon().exists())

    def test_a_percent_sign_in_the_players_path_is_refused_by_name(self):
        """GLib 2.80 drops an entry whose program path holds one, however it is written."""
        for folder, player in (("100% games", "nakagawa_player"), ("plain", "player%f")):
            with self.subTest(folder=folder, player=player):
                dest = self._unpacked_archive(folder, player=player)
                status, _out, err = self._run_main("--dest", str(dest), "--add-desktop-entry",
                                                   "--player", player)
                self.assertEqual(status, 1)
                self.assertIn("INSTALL_DESKTOP_ENTRY_PERCENT", err)
                self.assertFalse(self._entry().exists())
                self.assertFalse(self._icon().exists())
        # A field code in the player's own arguments is the caller's to write.
        dest = self._unpacked_archive("fine")
        status, _out, err = self._run_main("--dest", str(dest), "--add-desktop-entry", "--arguments=--iso %f")
        self.assertEqual((status, err), (0, ""))
        self.assertIn(" --iso %f\n", self._entry().read_text(encoding="utf-8"))

    def test_an_entry_value_reads_back_through_its_escapes(self):
        backslash = chr(92)
        written = "  " + "".join((backslash, "s", "a", backslash * 2, "b", backslash, "t", "c", backslash, "s")) + " "
        self.assertEqual(stage_install._entry_string_value(written), " a" + backslash + "b" + chr(9) + "c ")
        self.assertEqual(stage_install._entry_string_value("/plain/path"), "/plain/path")
        entry = self.root / "odd.desktop"
        entry.write_bytes(b"\xff\xfe")
        self.assertIsNone(stage_install.desktop_entry_player(entry))
        self.assertIsNone(stage_install.desktop_entry_player(self.root / "absent.desktop"))

    def test_desktop_icon_is_a_256_pixel_png(self):
        _, icon = stage_install.write_desktop_entry(self.root / "install")
        data = icon.read_bytes()
        self.assertEqual(data[:8], b"\x89PNG\r\n\x1a\n")
        self.assertEqual(struct.unpack_from(">II", data, 16), (256, 256))
        self.assertIn(data, stage_install.app_icon(), "the app icon's own 256 px image")

    def test_exec_escapes_quotes_and_field_codes(self):
        self.assertEqual(stage_install._exec_quote('a"b$c`d\\e%f'), '"a\\"b\\$c\\`d\\\\e%%f"')

    def test_a_path_with_a_backslash_a_space_and_a_quote_reads_back_whole(self):
        """#3925: Exec and TryExec take the spec's string escaping (and Exec its quoting first), so the
        desktop reads back the exact player path. The names are written through a patched ``resolve``
        because Windows, where this test also runs, cannot create them."""
        awkward = 'back\\slash and "quote" $HOME `tick`'
        dest = self.root / awkward
        player = dest / "bin" / "nakagawa_player"
        with mock.patch.object(Path, "resolve", lambda self, strict=False: self):
            entry, _icon = stage_install.write_desktop_entry(dest)
        section = desktop_entry_section(entry)
        self.assertEqual(desktop_exec_words(section["Exec"]), [str(player)])
        self.assertEqual(desktop_string(section["TryExec"]), str(player))
        self.assertEqual(desktop_string(section["Path"]), str(dest / "bin"))
        # The entry writes each value through the two escaping layers below, whatever the host's
        # path separator: Exec is the string rule over the quoted command line, TryExec the
        # string rule alone.
        self.assertEqual(section["Exec"], stage_install._entry_string(stage_install._exec_quote(str(player))))
        self.assertEqual(section["TryExec"], stage_install._entry_string(str(player)))
        # The layers, spelled out for one backslash, on a literal path every interpreter keeps
        # as written (#5348): on Windows the path above holds a separator where the backslash
        # was, and MSYS2's Python writes that separator as "/". The quoting doubles the
        # backslash, the string rule doubles each.
        literal = '/opt/back\\slash and "quote" $HOME `tick`/bin/nakagawa_player'
        self.assertEqual(stage_install._entry_string(stage_install._exec_quote(literal)),
                         '"/opt/back\\\\\\\\slash and \\\\"quote\\\\" \\\\$HOME \\\\`tick\\\\`'
                         '/bin/nakagawa_player"')
        self.assertEqual(stage_install._entry_string(literal),
                         "/opt/back\\\\slash and \"quote\" $HOME `tick`/bin/nakagawa_player")
        self.assertEqual(desktop_exec_words(stage_install._entry_string(stage_install._exec_quote(literal))),
                         [literal])
        self.assertEqual(desktop_string(stage_install._entry_string(literal)), literal)

    def test_arguments_follow_the_player_and_spaces_at_the_ends_survive(self):
        dest = self.root / "install "
        with mock.patch.object(Path, "resolve", lambda self, strict=False: self):
            entry, _icon = stage_install.write_desktop_entry(dest / " bin-parent ", "  --fullscreen %f  ",
                                                             player_name="player ")
        section = desktop_entry_section(entry)
        player = str(dest / " bin-parent " / "bin" / "player ")
        self.assertEqual(desktop_exec_words(section["Exec"].replace(" %f", "")), [player, "--fullscreen"])
        self.assertTrue(section["Exec"].endswith('" --fullscreen %f'), section["Exec"])
        self.assertEqual(desktop_string(section["TryExec"]), player)
        self.assertTrue(section["TryExec"].endswith("\\s"), section["TryExec"])

    def test_a_tab_is_escaped_and_another_control_character_is_refused(self):
        with mock.patch.object(Path, "resolve", lambda self, strict=False: self):
            entry, _icon = stage_install.write_desktop_entry(self.root / "a\tb")
            section = desktop_entry_section(entry)
            self.assertNotIn("\t", section["TryExec"])
            self.assertEqual(desktop_string(section["TryExec"]), str(self.root / "a\tb" / "bin" / "nakagawa_player"))
            entry.unlink()
            for bad in ("a\x01b", "a\x1bb", "a\x7fb"):
                with self.subTest(name=bad), self.assertRaisesRegex(
                        stage_install.InstallError, "INSTALL_DESKTOP_ENTRY_CONTROL_CHARACTER: the install folder"):
                    stage_install.write_desktop_entry(self.root / bad)
        self.assertFalse(entry.exists())

    def test_marker_lists_both_integration_paths(self):
        dest = self.root / "install"
        stage_install.stage_install(dest, self.player, repo=self.repo)
        paths = stage_install.write_desktop_entry(dest)
        stage_install.record_integration(dest, paths)
        marker = json.loads((dest / stage_install.MARKER).read_text(encoding="utf-8"))
        self.assertEqual(marker["schema_version"], 2)
        self.assertEqual(marker["integration"], [str(p) for p in paths])
        self.assertEqual(len(marker["integration"]), 2)

    def test_relative_xdg_data_home_is_ignored(self):
        home = self.root / "home"
        with mock.patch.dict(os.environ, {"XDG_DATA_HOME": "relative/data"}), \
                mock.patch.object(stage_install.Path, "home", return_value=home):
            self.assertEqual(stage_install.xdg_data_home(), home / ".local" / "share")

    def test_windows_only_shortcut_flag_is_refused_on_linux(self):
        with contextlib.redirect_stderr(io.StringIO()) as stderr:
            status = stage_install.main(["--dest", str(self.root / "x"),
                                         "--player", str(self.player),
                                         "--shortcut", str(self.root / "x.lnk")])
        self.assertEqual(status, 1)
        self.assertIn("INSTALL_SHORTCUT_UNSUPPORTED", stderr.getvalue())
        self.assertFalse((self.root / "x").exists())


# 2026-10-01T00:00:00Z, an even second (MS-DOS times have two-second resolution).
_EPOCH = 1790812800
# Every kind of stage entry: nested files, a space and a non-ASCII name, an empty folder.
_STAGE_COMMIT = "c0ffee" + "0" * 34
_STAGE_FILES = {
    "START HERE.txt": b"start\n",
    "toolchain.json": json.dumps({"candidate": {"commit": _STAGE_COMMIT}}).encode("ascii"),
    "bin/nakagawa_player.exe": b"MZplayer",
    "bin/SDL3.dll": b"MZsdl",
    "bin/runtime-manifest.json": b"{}\n",
    "docs/SETUP.md": b"# Setup\n",
    "prereqs/msys64/ucrt64/bin/gcc.exe": b"MZgcc" * 4000,
    "source/fixtures/café.txt": "café\n".encode("utf-8"),
    "source/tools/nk_cli.py": b"print('cli')\n",
}
_STAGE_EMPTY = ("prereqs/msys64/tmp",)


def _no_runtime_check(_bin_dir):
    return None


def _make_stage(root: Path, *, reverse: bool, mtime: float) -> Path:
    """A staged release folder; creation order and file times vary, contents do not."""
    stage = root / "nakagawa-recomp-0.0.2-windows-x64"
    names = sorted(_STAGE_FILES, reverse=reverse)
    for name in names:
        path = stage / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(_STAGE_FILES[name])
        os.utime(path, (mtime, mtime))
    for name in _STAGE_EMPTY:
        (stage / name).mkdir(parents=True)
    # A stale SHA256SUMS.txt from an earlier step is rewritten, never trusted.
    (stage / "SHA256SUMS.txt").write_text("stale\r\n", encoding="utf-8")
    return stage


class DesktopBackendTests(unittest.TestCase):
    """#4055: a release's libSDL3.so.0 must name every backend library a desktop needs."""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.bin = Path(tmp.name) / "bin"
        self.bin.mkdir()
        self.backends = stage_runtime_dlls.LINUX_DESKTOP_BACKENDS["libSDL3.so.0"]

    def write_sdl3(self, *, without: str | None = None, needed: tuple[str, ...] = ()) -> None:
        data: bytes = synthetic_elf(soname="libSDL3.so.0", needed=("libc.so.6",) + needed)
        data += b"".join(name.encode("ascii") + b"\0" for _purpose, name in self.backends
                         if name != without and name not in needed)
        (self.bin / "libSDL3.so.0").write_bytes(data)

    def test_a_library_that_names_every_backend_passes(self) -> None:
        self.write_sdl3()
        self.assertEqual(stage_runtime_dlls.verify_desktop_backends(self.bin), ["libSDL3.so.0"])
        self.assertEqual(stage_runtime_dlls.main(["--target", str(self.bin), "--verify-desktop-backends"]), 0)

    def test_a_backend_linked_directly_counts(self) -> None:
        self.write_sdl3(needed=("libX11.so.6",))
        self.assertEqual(stage_runtime_dlls.verify_desktop_backends(self.bin), ["libSDL3.so.0"])

    def test_each_missing_backend_is_refused_by_name(self) -> None:
        for purpose, name in self.backends:
            with self.subTest(backend=name):
                self.write_sdl3(without=name)
                with self.assertRaises(stage_runtime_dlls.StageError) as raised:
                    stage_runtime_dlls.verify_desktop_backends(self.bin)
                message = str(raised.exception)
                self.assertTrue(message.startswith("RUNTIME_LIBRARY_BACKEND_MISSING: "), message)
                self.assertIn(f"{purpose} ({name})", message)
                for _other_purpose, other in self.backends:
                    if other != name:
                        self.assertNotIn(f"({other})", message)

    def test_a_longer_name_is_not_the_backend(self) -> None:
        """``libX11.so.6`` inside ``libX11.so.60`` or ``mylibX11.so.6`` is another library."""
        self.write_sdl3(without="libX11.so.6")
        library = self.bin / "libSDL3.so.0"
        library.write_bytes(library.read_bytes() + b"libX11.so.60\0mylibX11.so.6\0")
        with self.assertRaisesRegex(stage_runtime_dlls.StageError, "RUNTIME_LIBRARY_BACKEND_MISSING.*libX11"):
            stage_runtime_dlls.verify_desktop_backends(self.bin)

    def test_the_command_fails_by_name_and_a_missing_library_is_refused(self) -> None:
        self.write_sdl3(without="libpulse.so.0")
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            status = stage_runtime_dlls.main(["--target", str(self.bin), "--verify-desktop-backends"])
        self.assertEqual(status, 1)
        self.assertIn("RUNTIME_LIBRARY_BACKEND_MISSING", stderr.getvalue())
        self.assertIn("PulseAudio audio (libpulse.so.0)", stderr.getvalue())
        (self.bin / "libSDL3.so.0").unlink()
        with self.assertRaisesRegex(stage_runtime_dlls.StageError, "RUNTIME_FILE_MISSING: libSDL3.so.0"):
            stage_runtime_dlls.verify_desktop_backends(self.bin)


class PortableZipTests(unittest.TestCase):
    """--portable-zip: one commit and one staged folder give one ZIP, byte for byte (#324)."""

    def setUp(self) -> None:
        self._temp = tempfile.TemporaryDirectory()
        self.root = Path(self._temp.name)

    def tearDown(self):
        self._temp.cleanup()

    def _pins(self, fixture: Path, name: str = "pins.json") -> Path:
        files, folders = stage_install._stage_tree(fixture)
        commit = stage_install.staged_source_commit(fixture)
        pins = self.root / name
        pins.write_text(json.dumps({
            "format": "nakagawa-release-artifact-reference", "schema_version": 1,
            "source_commit": commit, "empty_folders": folders,
            "files": [{"path": rel, "size": path.stat().st_size,
                       "role": stage_install.publish_audit._artifact_role(rel),
                       "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
                      for rel, path in files if rel != "SHA256SUMS.txt"],
        }), encoding="utf-8")
        return pins

    def _zip(self, stage: Path, name: str = "out.zip", **kwargs) -> Path:
        out = self.root / name
        pins = kwargs.pop("artifact_reference", None) or self._pins(stage)
        stage_install.write_portable_zip(stage, out, source_date_epoch=kwargs.pop("epoch", _EPOCH),
                                         verify_runtime=kwargs.pop("verify", _no_runtime_check),
                                         artifact_reference=pins)
        return out

    def test_two_builds_of_the_same_stage_are_byte_identical(self):
        first = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        second = _make_stage(self.root / "b", reverse=True, mtime=1_800_000_000)
        one = self._zip(first, "one.zip")
        two = self._zip(second, "two.zip")
        self.assertEqual(one.read_bytes(), two.read_bytes())

    def test_entries_are_sorted_dated_normalised_and_relative(self):
        stage = _make_stage(self.root / "a", reverse=True, mtime=1_700_000_000)
        with zipfile.ZipFile(self._zip(stage)) as archive:
            infos = archive.infolist()
            names = [info.filename for info in infos]
            self.assertEqual(names, sorted(names, key=lambda name: name.encode("utf-8")))
            expected = sorted([*_STAGE_FILES, "SHA256SUMS.txt", *(f"{d}/" for d in _STAGE_EMPTY)],
                              key=lambda name: name.encode("utf-8"))
            self.assertEqual(names, expected)
            for info in infos:
                self.assertEqual(info.date_time, (2026, 10, 1, 0, 0, 0), info.filename)
                self.assertEqual(info.create_system, 3, info.filename)
                self.assertEqual(info.extra, b"", info.filename)
                self.assertFalse(info.filename.startswith("/") or ":" in info.filename)
                self.assertNotIn("..", info.filename.split("/"))
                mode = info.external_attr >> 16
                self.assertEqual(mode, 0o040755 if info.is_dir() else 0o100644, info.filename)
            self.assertEqual(archive.comment, b"")
            self.assertEqual(archive.read("source/fixtures/café.txt"), "café\n".encode())
            sums = archive.read("SHA256SUMS.txt").decode("utf-8").splitlines()
        listed = [line.split("  ", 1)[1] for line in sums]
        self.assertEqual(listed, sorted(_STAGE_FILES, key=lambda name: name.encode("utf-8")))
        for line in sums:
            digest, name = line.split("  ", 1)
            self.assertEqual(digest, hashlib.sha256(_STAGE_FILES[name]).hexdigest())

    def test_times_before_1980_are_clamped_not_rejected(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        with zipfile.ZipFile(self._zip(stage, epoch=0)) as archive:
            self.assertEqual({info.date_time for info in archive.infolist()}, {(1980, 1, 1, 0, 0, 0)})

    def test_epoch_comes_from_the_argument_then_the_environment_then_the_commit(self):
        repo = _fixture_repo(self.root)
        env = _fixture_git_env(GIT_COMMITTER_DATE="@1790000000 +0000")
        subprocess.run(["git", "-C", str(repo), "commit", "-q", "--allow-empty", "-m", "dated"],
                       check=True, env=env, capture_output=True)
        resolve = stage_install.resolve_source_date_epoch
        self.assertEqual(resolve("1234", repo=repo, env={"SOURCE_DATE_EPOCH": "99"}), 1234)
        self.assertEqual(resolve(None, repo=repo, env={"SOURCE_DATE_EPOCH": "99"}), 99)
        self.assertEqual(resolve(None, repo=repo, env={}), 1790000000)
        for bad in ("-5", "1.5", "now", "٣"):
            with self.assertRaisesRegex(stage_install.InstallError, "PORTABLE_EPOCH_INVALID"):
                resolve(bad, repo=repo, env={})

    def test_a_link_in_the_stage_is_refused(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        try:
            os.symlink(stage / "docs" / "SETUP.md", stage / "docs" / "link.md")
        except (OSError, NotImplementedError) as exc:
            self.skipTest(f"this host cannot create a symbolic link: {exc}")
        with self.assertRaisesRegex(stage_install.InstallError, "PORTABLE_STAGE_LINK"):
            self._zip(stage)
        self.assertFalse((self.root / "out.zip").exists())

    def test_git_metadata_in_the_stage_is_refused(self):
        stage = _make_stage(self.root / "g", reverse=False, mtime=1_700_000_000)
        (stage / "source" / ".git" / "objects").mkdir(parents=True)
        (stage / "source" / ".git" / "HEAD").write_text("ref: refs/heads/master\n", encoding="utf-8")
        with self.assertRaises(stage_install.InstallError) as caught:
            self._zip(stage)
        self.assertIn("PORTABLE_STAGE_GIT_METADATA", str(caught.exception))
        # Only an entry named exactly `.git`: `.github` and `.gitignore` are source files and stay.
        (stage / "source" / ".git" / "objects").rmdir()
        (stage / "source" / ".git" / "HEAD").unlink()
        (stage / "source" / ".git").rmdir()
        (stage / "source" / ".github").mkdir()
        (stage / "source" / ".github" / "x.yml").write_text("a: 1\n", encoding="utf-8")
        (stage / "source" / ".gitignore").write_text("build/\n", encoding="utf-8")
        names = zipfile.ZipFile(self._zip(stage, "kept.zip")).namelist()
        self.assertIn("source/.github/x.yml", names)
        self.assertIn("source/.gitignore", names)

    def test_existing_output_and_output_inside_the_stage_are_refused(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        (self.root / "out.zip").write_bytes(b"keep")
        with self.assertRaisesRegex(stage_install.InstallError, "PORTABLE_ZIP_EXISTS"):
            self._zip(stage)
        self.assertEqual((self.root / "out.zip").read_bytes(), b"keep")
        with self.assertRaisesRegex(stage_install.InstallError, "PORTABLE_ZIP_INSIDE_STAGE"):
            stage_install.write_portable_zip(stage, stage / "self.zip", source_date_epoch=_EPOCH,
                                             verify_runtime=_no_runtime_check)

    def test_unverified_runtime_folder_is_refused(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        (stage / "bin" / "runtime-manifest.json").unlink()
        with self.assertRaisesRegex(stage_install.InstallError,
                                    "PORTABLE_RUNTIME_UNVERIFIED: RUNTIME_MANIFEST_MISSING"):
            stage_install.write_portable_zip(stage, self.root / "out.zip", source_date_epoch=_EPOCH)
        self.assertFalse((self.root / "out.zip").exists())

    def test_cli_writes_the_zip_and_reports_it(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        head = stage_install.resolve_commit("HEAD")
        (stage / "toolchain.json").write_text(json.dumps({"candidate": {"commit": head}}), encoding="utf-8")
        out = self.root / "cli.zip"
        with mock.patch.object(stage_install.stage_runtime_dlls, "verify_runtime_manifest",
                               _no_runtime_check), \
                contextlib.redirect_stdout(io.StringIO()) as stdout:
            status = stage_install.main(["--portable-zip", str(out), "--zip-stage", str(stage),
                                         "--artifact-reference", str(self._pins(stage)),
                                         "--source-date-epoch", str(_EPOCH)])
        self.assertEqual(status, 0)
        report = json.loads(stdout.getvalue())
        self.assertEqual(report["event"], "portable-zip")
        self.assertEqual(report["sha256"], hashlib.sha256(out.read_bytes()).hexdigest())
        self.assertEqual(report["source_date_epoch"], _EPOCH)
        self.assertEqual(report["source_commit"], head)
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            stage_install.main(["--portable-zip", str(out)])

    def test_the_summary_names_the_source_commit_and_the_checksum_list(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        summary = stage_install.write_portable_zip(stage, self.root / "out.zip", source_date_epoch=_EPOCH,
                                                   verify_runtime=_no_runtime_check,
                                                   expected_commit=_STAGE_COMMIT,
                                                   artifact_reference=self._pins(stage))
        self.assertEqual(summary["source_commit"], _STAGE_COMMIT)
        with zipfile.ZipFile(self.root / "out.zip") as archive:
            sums = archive.read("SHA256SUMS.txt")
            self.assertEqual(json.loads(archive.read("toolchain.json"))["candidate"]["commit"], _STAGE_COMMIT)
        self.assertEqual(summary["sha256sums_sha256"], hashlib.sha256(sums).hexdigest())

    def test_a_stage_without_its_source_commit_is_refused(self):
        cases = {
            "missing": None,
            "not JSON": b"{",
            "no candidate": b'{"tools": {}}',
            "short commit": json.dumps({"candidate": {"commit": _STAGE_COMMIT[:12]}}).encode("ascii"),
            "upper case": json.dumps({"candidate": {"commit": _STAGE_COMMIT.upper()}}).encode("ascii"),
        }
        for label, content in cases.items():
            with self.subTest(label):
                stage = _make_stage(self.root / label, reverse=False, mtime=1_700_000_000)
                record = stage / "toolchain.json"
                if content is None:
                    record.unlink()
                else:
                    record.write_bytes(content)
                out = self.root / f"{label}.zip"
                with self.assertRaisesRegex(stage_install.InstallError, "PORTABLE_SOURCE_COMMIT_MISSING"):
                    stage_install.write_portable_zip(stage, out, source_date_epoch=_EPOCH,
                                                     verify_runtime=_no_runtime_check)
                self.assertFalse(out.exists())

    def test_a_stage_built_from_another_commit_is_refused(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        out = self.root / "out.zip"
        with self.assertRaisesRegex(stage_install.InstallError,
                                    f"PORTABLE_SOURCE_COMMIT_MISMATCH: the stage was built from {_STAGE_COMMIT}"):
            stage_install.write_portable_zip(stage, out, source_date_epoch=_EPOCH,
                                             verify_runtime=_no_runtime_check, expected_commit="1" * 40)
        self.assertFalse(out.exists())

    def _cli_zip(self, stage: Path, out: Path, record: Path, revision: str,
                 *reference_options: str, verify_runtime=_no_runtime_check) -> tuple[int, str]:
        stderr = io.StringIO()
        with mock.patch.object(stage_install.stage_runtime_dlls, "verify_runtime_manifest",
                               verify_runtime), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
            status = stage_install.main(["--portable-zip", str(out), "--zip-stage", str(stage),
                                         "--source-date-epoch", str(_EPOCH), "--revision", revision,
                                         "--record", str(record),
                                         *(reference_options or ("--artifact-reference", str(self._pins(stage))))])
        return status, stderr.getvalue()

    @staticmethod
    def _write_member(root: Path, name: str, data: bytes) -> None:
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def test_cli_packs_reference_bound_bundle_and_prerequisite_members(self):
        head = stage_install.resolve_commit("HEAD")
        stage = _make_stage(self.root / "stage", reverse=False, mtime=1_700_000_000)
        reference = _make_stage(self.root / "reference", reverse=True, mtime=1_800_000_000)
        bundle = self.root / "attested-bundle"
        prereqs = self.root / "pinned-prereqs"
        toolchain = json.dumps({"candidate": {"commit": head}}).encode()
        pe = b"MZ" + bytes(58) + (64).to_bytes(4, "little") + b"PE\0\0"
        iso = bytes(0x8001) + b"CD001"
        runtime_members = {name: data for name, data in _STAGE_FILES.items() if name.startswith("bin/")}
        runtime_members.update({"bin/nakagawa_player.exe": pe + b"player",
                                "bin/demos/packages/TEST00008/demo.exe": pe + b"demo",
                                "bin/demos/images/TEST00008.iso": iso, "toolchain.json": toolchain})
        prereq_members = {name.removeprefix("prereqs/"): data for name, data in _STAGE_FILES.items()
                          if name.startswith("prereqs/")}
        prereq_members.update({"python/python.exe": pe + b"python",
                               "msys64/ucrt64/bin/make.exe": pe + b"make",
                               "msys64/ucrt64/lib/support.a": b"archive support"})
        # Build the approved inputs before assembling either release layout.
        for name, data in runtime_members.items():
            self._write_member(bundle, name, data)
        for name, data in prereq_members.items():
            self._write_member(prereqs, name, data)
        for name in _STAGE_EMPTY:
            if name.startswith("bin/"):
                (bundle / name).mkdir(parents=True, exist_ok=True)
            if name.startswith("prereqs/"):
                (prereqs / name.removeprefix("prereqs/")).mkdir(parents=True, exist_ok=True)
        for layout in (stage, reference):
            for name in runtime_members:
                self._write_member(layout, name, (bundle / name).read_bytes())
            for name in prereq_members:
                self._write_member(layout, f"prereqs/{name}", (prereqs / name).read_bytes())
        options = ("--artifact-reference", str(reference), "--approved-bundle", str(bundle),
                   "--approved-prereqs", str(prereqs))
        out, record = self.root / "out.zip", self.root / "out.json"
        self.assertEqual(self._cli_zip(stage, out, record, head, *options), (0, ""))
        with zipfile.ZipFile(out) as archive:
            self.assertEqual(archive.read("prereqs/python/python.exe"), prereq_members["python/python.exe"])
            self.assertEqual(archive.read("prereqs/msys64/ucrt64/bin/make.exe"), prereq_members["msys64/ucrt64/bin/make.exe"])
            self.assertEqual(archive.read("bin/demos/images/TEST00008.iso"), iso)
        # Two mutually matching layouts cannot approve a change to any upstream role.
        for path in ("bin/nakagawa_player.exe", "bin/demos/images/TEST00008.iso",
                     "prereqs/python/python.exe", "prereqs/msys64/ucrt64/bin/make.exe"):
            with self.subTest(path=path):
                original = (stage / path).read_bytes()
                altered = (bytes([original[0] ^ 1]) + original[1:] if path.endswith(".iso")
                           else original[:-1] + bytes([original[-1] ^ 1]))
                for layout in (stage, reference):
                    self._write_member(layout, path, altered)
                rejected = self.root / "rejected.zip"
                rejected_record = self.root / "rejected.json"
                status, error = self._cli_zip(stage, rejected, rejected_record, head, *options)
                self.assertEqual(status, 1)
                self.assertIn(f"ARTIFACT_REFERENCE_ROLE_MISMATCH: {path}", error)
                self.assertFalse(rejected.exists() or rejected_record.exists())
                for layout in (stage, reference):
                    self._write_member(layout, path, original)
        for layout in (stage, reference):
            (layout / "prereqs/python/python.exe").unlink()
        status, error = self._cli_zip(stage, rejected, rejected_record, head, *options)
        self.assertEqual(status, 1)
        self.assertIn("ARTIFACT_REFERENCE_ROLE_MISSING: prereqs/python/python.exe", error)
        self.assertFalse(rejected.exists() or rejected_record.exists())

    def test_cli_preserves_approved_signing_record_and_binds_its_final_hashes(self):
        head = stage_install.resolve_commit("HEAD")
        stage = self.root / "signed-stage"
        reference = self.root / "signed-reference"
        bundle = self.root / "approved-signed-bundle"
        attested = self.root / "attested-pre-sign-bundle"
        layouts = (stage, reference, bundle)
        unsigned = {"bin/nakagawa_player.exe": b"unsigned player", "bin/production_smoke.exe": b"unsigned smoke"}
        signed = {"bin/nakagawa_player.exe": b"synthetic signed player", "bin/production_smoke.exe": b"synthetic signed smoke"}
        path_to_manifest = "bin/runtime-manifest.json"
        for layout, files in ((attested, unsigned), (bundle, signed)):
            for name, data in files.items():
                self._write_member(layout, name, data)
            stage_runtime_dlls.write_runtime_manifest(layout / "bin", imports_of=lambda _path: [])
            files[path_to_manifest] = (layout / path_to_manifest).read_bytes()

        def digest(data):
            return hashlib.sha256(data).hexdigest()

        signing = {
            "format": "nakagawa-signing-record", "schema": 1, "test_certificate": False,
            "signer_subject": "synthetic witness", "signer_thumbprint": "1" * 40,
            "digest_algorithm": "sha256", "timestamped": True,
            "files": [{"path": path, "unsigned_sha256": digest(unsigned[path]), "signed_sha256": digest(signed[path])}
                      for path in unsigned if path != path_to_manifest],
            "refreshed_files": [{"path": path_to_manifest, "attested_sha256": digest(unsigned[path_to_manifest]),
                                 "refreshed_sha256": digest(signed[path_to_manifest])}],
        }
        record_name = "signing-record.json"
        toolchain = json.dumps({"candidate": {"commit": head}}).encode()
        self._write_member(attested, "toolchain.json", toolchain)
        for name, data in unsigned.items():
            self._write_member(attested, name, data)
        for layout in layouts:
            self._write_member(layout, "toolchain.json", toolchain)
            for name, data in signed.items():
                self._write_member(layout, name, data)

        def copy_record():
            content = (json.dumps(signing, indent=2) + "\n").encode()
            for layout in layouts:
                self._write_member(layout, record_name, content)
            return content

        without_originals = ("--artifact-reference", str(reference), "--approved-bundle", str(bundle))
        options = (*without_originals, "--attested-bundle", str(attested))
        verify_runtime = stage_runtime_dlls.verify_runtime_manifest

        def verify_synthetic_runtime(bin_dir):
            return verify_runtime(bin_dir, imports_of=None, require_licence_records=False)

        def published(label, record_bytes):
            out, release_record = self.root / f"{label}.zip", self.root / f"{label}.json"
            self.assertEqual(self._cli_zip(stage, out, release_record, head, *options,
                                           verify_runtime=verify_synthetic_runtime), (0, ""))
            self.assertTrue(release_record.is_file())
            self.assertFalse(out.with_suffix(".zip.part").exists())
            with zipfile.ZipFile(out) as archive:
                self.assertEqual(archive.read(record_name), record_bytes)
                self.assertIn(f"{digest(record_bytes)}  {record_name}\n", archive.read("SHA256SUMS.txt").decode())
                for name, data in signed.items():
                    self.assertEqual(archive.read(name), data)

        def refused(message, reference_options=options, *, record_path=None, zip_path=None):
            rejected = zip_path or self.root / "rejected.zip"
            rejected_record = record_path or self.root / "rejected.json"
            status, error = self._cli_zip(stage, rejected, rejected_record, head, *reference_options,
                                          verify_runtime=verify_synthetic_runtime)
            self.assertEqual(status, 1)
            self.assertIn(message, error)
            self.assertFalse(rejected.exists() or rejected_record.exists() or rejected.with_suffix(".zip.part").exists())

        approved_record = copy_record()
        published("signed", approved_record)
        refused("PORTABLE_RECORD_OVERLAPS_REFERENCE", record_path=attested / "audit.json")
        refused("ARTIFACT_REFERENCE_NOT_SEPARATE", zip_path=attested / "unpublished.zip")
        refused("ARTIFACT_REFERENCE_NOT_SEPARATE", (*without_originals, "--attested-bundle", str(bundle)))
        self._write_member(attested, "toolchain.json", toolchain + b" ")
        refused("ARTIFACT_REFERENCE_ROLE_MISMATCH: toolchain.json")
        self._write_member(attested, "toolchain.json", toolchain)

        inventory_row = signing["refreshed_files"][0]
        inventory_row["attested_sha256"] = None
        copy_record()
        # Even matching signed layouts cannot use null to hide a real original.
        refused("ARTIFACT_SIGNING_RECORD_INVALID: invalid attested_sha256")
        (attested / path_to_manifest).unlink()
        refused("ARTIFACT_SIGNING_RECORD_INVALID: invalid attested_sha256", without_originals)
        published("signed-legacy", copy_record())
        del inventory_row["attested_sha256"]
        copy_record()
        refused("ARTIFACT_SIGNING_RECORD_INVALID: invalid attested_sha256")
        inventory_row["attested_sha256"] = "invalid"
        copy_record()
        refused("ARTIFACT_SIGNING_RECORD_INVALID: invalid attested_sha256")
        self._write_member(attested, path_to_manifest, unsigned[path_to_manifest])
        inventory_row["attested_sha256"] = digest(unsigned[path_to_manifest])
        copy_record()

        for layout in (stage, reference):
            (layout / record_name).unlink()
        refused("ARTIFACT_REFERENCE_ROLE_MISSING: signing-record.json")

        for layout in (stage, reference):
            self._write_member(layout, record_name, approved_record.replace(b"synthetic witness", b"synthetic changed"))
        refused("ARTIFACT_REFERENCE_ROLE_MISMATCH: signing-record.json")

        for row in signing["files"]:
            for field, code in (("unsigned_sha256", "ARTIFACT_SIGNING_RECORD_ORIGINAL_DIGEST"),
                                ("signed_sha256", "ARTIFACT_SIGNING_RECORD_DIGEST")):
                with self.subTest(path=row["path"], field=field):
                    previous = row[field]
                    row[field] = "0" * 64
                    copy_record()
                    refused(f"{code}: {row['path']}")
                    row[field] = previous
        for field, code in (("attested_sha256", "ARTIFACT_SIGNING_RECORD_ORIGINAL_DIGEST"),
                            ("refreshed_sha256", "ARTIFACT_SIGNING_RECORD_DIGEST")):
            with self.subTest(path=path_to_manifest, field=field):
                previous = inventory_row[field]
                inventory_row[field] = "0" * 64
                copy_record()
                refused(f"{code}: {path_to_manifest}")
                inventory_row[field] = previous

    def test_cli_rejects_closed_zip_with_an_unexpected_member_and_publishes_nothing(self):
        head = stage_install.resolve_commit("HEAD")
        reference = _make_stage(self.root / "reference", reverse=True, mtime=1_800_000_000)
        (reference / "toolchain.json").write_text(json.dumps({"candidate": {"commit": head}}), encoding="utf-8")
        pins = self._pins(reference)
        stage = self.root / "stage"
        shutil.copytree(reference, stage)
        (stage / "docs/unlisted.txt").write_bytes(b"\0PSF synthetic signature marker")
        out, record = self.root / "out.zip", self.root / "out.json"
        peek = stage_install.publish_audit.audit_artifact

        def inspect_closed_zip(partial, expectation):
            self.assertEqual(partial.name, "out.zip.part")
            with zipfile.ZipFile(partial) as archive:
                self.assertIn("docs/unlisted.txt", archive.namelist())
            return peek(partial, expectation)

        with mock.patch.object(stage_install.publish_audit, "audit_artifact", side_effect=inspect_closed_zip) as gate:
            status, error = self._cli_zip(stage, out, record, head, "--artifact-reference", str(pins))
        self.assertEqual(status, 1)
        self.assertIn("ARTIFACT_MEMBER_UNEXPECTED: docs/unlisted.txt", error)
        gate.assert_called_once()
        self.assertFalse(out.exists() or record.exists() or out.with_suffix(".zip.part").exists())

    def test_proof_is_required_for_a_portable_zip(self):
        stage = _make_stage(self.root / "stage", reverse=False, mtime=1_700_000_000)
        out = self.root / "out.zip"
        with self.assertRaisesRegex(stage_install.InstallError, "PORTABLE_ARTIFACT_REFERENCE_REQUIRED"):
            stage_install.write_portable_zip(stage, out, source_date_epoch=_EPOCH, verify_runtime=_no_runtime_check)
        self.assertFalse(out.exists())

    def test_a_release_dry_run_gives_two_identical_records(self):
        head = stage_install.resolve_commit("HEAD")
        records = []
        for side, reverse, mtime in (("a", False, 1_700_000_000), ("b", True, 1_800_000_000)):
            stage = _make_stage(self.root / side, reverse=reverse, mtime=mtime)
            (stage / "toolchain.json").write_text(json.dumps({"candidate": {"commit": head}}), encoding="utf-8")
            out = self.root / side / "nakagawa-recomp-0.0.2-windows-x64.zip"
            record = self.root / side / "record.json"
            status, stderr = self._cli_zip(stage, out, record, "HEAD")
            self.assertEqual(status, 0, stderr)
            records.append((record.read_bytes(), out))
        self.assertEqual(records[0][0], records[1][0])
        self.assertEqual(records[0][1].read_bytes(), records[1][1].read_bytes())
        record = json.loads(records[0][0])
        self.assertEqual(record["format"], "nakagawa-portable-zip-record")
        self.assertEqual(record["zip_name"], "nakagawa-recomp-0.0.2-windows-x64.zip")
        self.assertEqual(record["sha256"], hashlib.sha256(records[0][1].read_bytes()).hexdigest())
        self.assertEqual(record["source_commit"], head)
        self.assertNotIn("zip", record)
        self.assertNotIn(str(self.root), records[0][0].decode("ascii"))
        self.assertNotIn(str(self.root).replace("\\", "\\\\"), records[0][0].decode("ascii"))

    def test_the_record_never_lands_on_the_zip_or_in_the_stage(self):
        head = stage_install.resolve_commit("HEAD")
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        (stage / "toolchain.json").write_text(json.dumps({"candidate": {"commit": head}}), encoding="utf-8")
        out = self.root / "out.zip"
        # The relative and upper-case spellings reach the same files (the latter on a
        # case-insensitive file system only, where the comparison must agree). A relative
        # record is resolved against the working directory, so this case runs from the
        # fixture's volume: os.path.relpath() cannot cross drives on Windows.
        original = Path.cwd()
        os.chdir(self.root)
        try:
            cases = [(out, out, "PORTABLE_RECORD_IS_ZIP"),
                     (out, Path("out.zip"), "PORTABLE_RECORD_IS_ZIP"),
                     (out, out / "record.json", "PORTABLE_RECORD_IS_ZIP"),
                     (self.root / "rec" / "out.zip", self.root / "rec", "PORTABLE_RECORD_IS_ZIP"),
                     (out, stage / "record.json", "PORTABLE_RECORD_INSIDE_STAGE")]
            if os.name == "nt":
                cases.append((out, Path(str(out).upper()), "PORTABLE_RECORD_IS_ZIP"))
            for zip_path, record, code in cases:
                with self.subTest(record=str(record)):
                    status, stderr = self._cli_zip(stage, zip_path, record, "HEAD")
                    self.assertEqual(status, 1)
                    self.assertIn(code, stderr)
                    self.assertFalse(zip_path.exists())
                    self.assertFalse((stage / "record.json").exists())
        finally:
            os.chdir(original)

    def _record_reference_inputs(self):
        stage = self.root / "stage"
        reference = self.root / "reference"
        bundle = self.root / "bundle"
        prereqs = self.root / "prereqs"
        head = stage_install.resolve_commit("HEAD")
        data = json.dumps({"candidate": {"commit": head}}).encode()
        for layout in (stage, reference, bundle):
            self._write_member(layout, "toolchain.json", data)
        (bundle / "bin").mkdir()
        prereqs.mkdir()
        flags = ("--artifact-reference", str(reference), "--approved-bundle", str(bundle),
                 "--approved-prereqs", str(prereqs))
        return stage, reference, bundle, prereqs, flags

    def test_record_cannot_write_inside_any_verification_input(self):
        stage, reference, bundle, prereqs, flags = self._record_reference_inputs()
        out = self.root / "out.zip"
        for root in (reference, bundle, prereqs):
            with self.subTest(root=root.name):
                record = root / "new" / "record.json"
                status, error = self._cli_zip(stage, out, record, "HEAD", *flags)
                self.assertEqual(status, 1)
                self.assertIn("PORTABLE_RECORD_OVERLAPS_REFERENCE", error)
                self.assertFalse(out.exists() or record.parent.exists())

    def test_record_refuses_an_alias_into_the_verification_input(self):
        stage, reference, _, _, flags = self._record_reference_inputs()
        alias = self.root / "alias"
        try:
            os.symlink(reference, alias, target_is_directory=True)
        except (OSError, NotImplementedError) as exc:
            self.skipTest(f"this host cannot create a directory alias: {exc}")
        out = self.root / "out.zip"
        status, error = self._cli_zip(stage, out, alias / "record.json", "HEAD", *flags)
        self.assertEqual(status, 1)
        self.assertIn("PORTABLE_RECORD_OVERLAPS_REFERENCE", error)
        self.assertFalse(out.exists() or (reference / "record.json").exists())

    def test_record_without_a_portable_zip_is_an_error(self):
        with contextlib.redirect_stderr(io.StringIO()) as stderr, self.assertRaises(SystemExit):
            stage_install.main(["--dest", str(self.root / "install"), "--record", str(self.root / "r.json")])
        self.assertIn("--record goes with --portable-zip", stderr.getvalue())

    def test_an_unknown_revision_writes_nothing(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        out = self.root / "out.zip"
        status, stderr = self._cli_zip(stage, out, self.root / "record.json", "no-such-revision-324")
        self.assertEqual(status, 1)
        self.assertIn("PORTABLE_REVISION_UNRESOLVED", stderr)
        self.assertFalse(out.exists())
        self.assertFalse((self.root / "record.json").exists())

    def test_a_missing_git_is_a_failure_line_with_one_code(self):
        with mock.patch.object(stage_install.subprocess, "run", side_effect=FileNotFoundError("git")):
            with self.assertRaises(stage_install.InstallError) as caught:
                stage_install.resolve_commit("HEAD")
        message = str(caught.exception)
        self.assertTrue(message.startswith("PORTABLE_REVISION_UNRESOLVED: "), message)
        self.assertNotIn("INSTALL_SOURCE_EXPORT_FAILED", message)
        self.assertIn("could not run", message)

    def test_a_sha256_repository_commit_is_accepted(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        commit = "ab" * 32
        (stage / "toolchain.json").write_text(json.dumps({"candidate": {"commit": commit}}), encoding="utf-8")
        self.assertEqual(stage_install.staged_source_commit(stage), commit)

    def test_the_cli_refuses_another_revision_and_an_existing_record(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        out = self.root / "out.zip"
        status, stderr = self._cli_zip(stage, out, self.root / "record.json", "HEAD")
        self.assertEqual(status, 1)
        self.assertIn("PORTABLE_SOURCE_COMMIT_MISMATCH", stderr)
        self.assertFalse(out.exists())
        self.assertFalse((self.root / "record.json").exists())
        (self.root / "record.json").write_bytes(b"keep")
        status, stderr = self._cli_zip(stage, out, self.root / "record.json", "HEAD")
        self.assertEqual(status, 1)
        self.assertIn("PORTABLE_RECORD_EXISTS", stderr)
        self.assertFalse(out.exists())
        self.assertEqual((self.root / "record.json").read_bytes(), b"keep")


#: The Linux archive's name and its one top-level folder (#306).
_TAR_ROOT = "nakagawa-recomp-0.0.2-linux-x64"
_TAR_NAME = f"{_TAR_ROOT}.tar.gz"
#: The staged files a synthetic stage marks as programs; the Linux player itself has no suffix.
_TAR_PROGRAMS = frozenset({"bin/nakagawa_player.exe", "prereqs/msys64/ucrt64/bin/gcc.exe"})


def _programs_by_name(stage: Path):
    """An execute-bit reader that any host runs: the files named in _TAR_PROGRAMS are programs."""
    return lambda path: path.relative_to(stage.resolve()).as_posix() in _TAR_PROGRAMS


def _reference_pins(fixture: Path, pins: Path) -> Path:
    """An independent pin map of ``fixture``, the form a separately approved reference takes."""
    files, folders = stage_install._stage_tree(fixture)
    pins.write_text(json.dumps({
        "format": "nakagawa-release-artifact-reference", "schema_version": 1,
        "source_commit": stage_install.staged_source_commit(fixture), "empty_folders": folders,
        "files": [{"path": rel, "size": path.stat().st_size,
                   "role": stage_install.publish_audit._artifact_role(rel),
                   "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
                  for rel, path in files if rel != "SHA256SUMS.txt"],
    }), encoding="utf-8")
    return pins


@unittest.skipUnless(sys.platform == "linux", "NOT_RUN: the offline rebuild needs Linux seccomp")
class OfflineRebuildTests(unittest.TestCase):
    """#6170. The guest and its PSP records (PSP-A1-01 and others) are in tests/native/cpu_lle_selftest.c."""

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.stage = self.root / "stage"
        self.source = self.stage / "source"
        self.original = self.root / "original"
        self.original.write_bytes(random.Random(6170).randbytes(256))

    def _stage(self, *, full=False, recipe="cpu-lle-selftest:\n", omit=None, change=None,
               prerequisite=None, notice_source=None, epoch=_EPOCH):
        if full:
            commit = stage_install.export_source(stage_install.ROOT, self.source)
        else:
            commit = _STAGE_COMMIT
            (self.source / "docs").mkdir(parents=True)
            (self.source / "assets").mkdir()
            shutil.copyfile(stage_install.ROOT / "docs/LINUX_DEVELOPMENT.md", self.source / "docs/LINUX_DEVELOPMENT.md")
            (self.source / "Makefile").write_text(recipe, encoding="utf-8")
            # A packed ZIP names the build of its tree (#4266).
            for name in ("tools/codegen.py", "tools/title_codegen_plan.py", *package_cache.ANALYZER_SOURCES):
                (self.source / name).parent.mkdir(parents=True, exist_ok=True)
                (self.source / name).write_text("# synthetic\n", encoding="utf-8")

        # Fill the download cache with synthetic inputs. None of these tools can run.
        cache = self.root / "cache"

        def pin(path):
            return {"id": path.parent.name, "version": "1", "filename": path.name,
                    "url": f"https://example.invalid/{path.name}", "allowed_hosts": ["example.invalid"],
                    "size_bytes": path.stat().st_size, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}

        cached = cache / "sources/example/example.c"
        cached.parent.mkdir(parents=True)
        cached.write_bytes(prerequisite or b"/* synthetic prerequisite */\n")
        artifacts = []
        path = cache / "python/python.zip"
        path.parent.mkdir()
        with zipfile.ZipFile(path, "w") as archive:
            archive.writestr("python.exe", b"synthetic tool\n")
        # Every build tool that a bundle must hold (#4266), as one package.
        package = cache / "msys64/msys64.tar.gz"
        package.parent.mkdir()
        with tarfile.open(package, "w:gz") as archive:
            tools = {name.removeprefix("msys64/").replace("*", "1.0"):
                     (synthetic_pe() if name.endswith((".exe", ".dll")) else b"") + b"synthetic tool\n"
                     for name in BUNDLE_REQUIRED_FILES if name.startswith("msys64/")}
            for name, data in {".PKGINFO": b"pkgname = msys64\npkgver = 1\n", **tools}.items():
                info = tarfile.TarInfo(name)
                info.size = len(data)
                archive.addfile(info, io.BytesIO(data))
        for packed, kind in ((path, "zip"), (package, "tar.gz")):
            artifacts.append({**pin(packed), "install_subdir": packed.parent.name, "archive_format": kind,
                              "license": "GPL-3.0-or-later", "source": "example"})
        manifest = self.source / "assets/prereq_manifest.json"
        manifest.write_text(json.dumps({"sources": [pin(cached)], "artifacts": artifacts}), encoding="utf-8")
        stage_bundle(manifest, self.stage / "prereqs", cache)
        sources = stage_sources(manifest, self.root / "sources.zip", cache)
        (self.root / "sources.json").write_text(json.dumps(sources), encoding="utf-8")
        (self.stage / "toolchain.json").write_text(json.dumps({"candidate": {"commit": commit}}), encoding="utf-8")
        binary = self.stage / "bin"
        (binary / "THIRD_PARTY_NOTICES").mkdir(parents=True)
        index = {"source": notice_source or {"commit": commit}, "components": []}
        (binary / "THIRD_PARTY_NOTICES/index.json").write_text(json.dumps(index), encoding="utf-8")
        (binary / "nakagawa_player").write_bytes(synthetic_elf())
        stage_runtime_dlls.write_runtime_manifest(binary)
        (binary / "SOURCE.txt").write_text(package_notices.render_source_notice(index["source"]), encoding="utf-8")
        (binary / "RELINK.md").write_text(package_notices.render_relink_guide(), encoding="utf-8")
        for name in ("LICENSE", "NOTICE.md"):
            shutil.copyfile(stage_install.ROOT / name, self.stage / name)
        if omit:
            (self.stage / omit).unlink()
        if change:
            name, data = change
            (self.stage / name).write_bytes(data)
        self._pack(commit, epoch)
        return commit

    def _pack(self, commit, epoch, verify_runtime=None):
        pins = _reference_pins(self.stage, self.root / "pins.json")
        summary = stage_install.write_portable_zip(self.stage, self.root / "portable.zip", source_date_epoch=epoch,
                                                   expected_commit=commit, artifact_reference=pins,
                                                   verify_runtime=verify_runtime)
        (self.root / "record.json").write_bytes(stage_install.portable_zip_record(summary))

    def _verify(self):
        args = argparse.Namespace(
            revision=_STAGE_COMMIT, package=self.root / "portable.zip", artifact_reference=self.root / "pins.json",
            record=self.root / "record.json", source_archive=self.root / "sources.zip",
            source_record=self.root / "sources.json", original_bytes=[self.original])
        with tempfile.TemporaryDirectory() as folder, mock.patch.object(rebuild, "_build") as build, \
                mock.patch.object(stage_install, "scan_original_bytes", wraps=stage_install.scan_original_bytes) as scan:
            work = Path(folder)
            rebuild._verify(args, work)
            self.assertCountEqual([call.args[0] for call in scan.call_args_list],
                                  [work / "sources.zip", work / "portable.zip"])
            build.assert_called_once_with(work / "layout/source", work, _STAGE_COMMIT)

    def test_both_source_receipts_reach_the_build(self):
        # ZIP stores an odd second rounded down. The record keeps the original epoch.
        self._stage(epoch=_EPOCH + 1)
        path = self.root / "sources.json"
        receipt = json.loads(path.read_bytes())
        receipt.pop("event", None)
        for saved in (receipt, {"event": "sources-staged", **receipt}):
            with self.subTest(event=saved.get("event")):
                path.write_text(json.dumps(saved), encoding="utf-8")
                self._verify()

    def test_runtime_manifest_must_match_even_a_pinned_player(self):
        # Bypass only the writer's check so the verifier gets a stale manifest.
        commit = self._stage()
        (self.stage / "bin/nakagawa_player").write_bytes(synthetic_elf() + b"changed")
        (self.root / "portable.zip").unlink()
        self._pack(commit, _EPOCH, _no_runtime_check)
        with self.assertRaisesRegex(stage_runtime_dlls.RuntimeManifestError, "RUNTIME_FILE_CHANGED: nakagawa_player"):
            self._verify()

    def test_matching_source_notice_with_local_changes(self):
        self._stage(notice_source={"commit": _STAGE_COMMIT, "local_changes": True})
        with self.assertRaisesRegex(RuntimeError, "REBUILD_SOURCE_MISMATCH: check bin/SOURCE.txt"):
            self._verify()

    def test_matching_source_notice_with_another_commit(self):
        self._stage(notice_source={"commit": "a" * 40})
        with self.assertRaisesRegex(RuntimeError, "REBUILD_SOURCE_MISMATCH: check bin/SOURCE.txt"):
            self._verify()

    def test_one_wrong_zip_date_with_the_right_digest(self):
        zip_info = stage_install._zip_info

        def dated(name, date_time, **kwargs):
            if name == "source/Makefile":
                date_time = stage_install._zip_date_time(_EPOCH + 2)
            return zip_info(name, date_time, **kwargs)

        # The packer's own audit refuses it, inside a packed archive too (#4266).
        with mock.patch.object(stage_install, "_zip_info", dated), \
                self.assertRaisesRegex(stage_install.InstallError, "ARTIFACT_ZIP_BYTES"):
            self._stage()

    def test_a_zip_date_other_than_the_records(self):
        self._stage()
        path = self.root / "record.json"
        record = json.loads(path.read_bytes())
        record["source_date_epoch"] += 2
        path.write_text(json.dumps(record), encoding="utf-8")
        with self.assertRaisesRegex(RuntimeError, "REBUILD_RECORD_MISMATCH: wrong ZIP date"):
            self._verify()

    def test_bad_zip_epoch(self):
        self._stage()
        path = self.root / "record.json"
        record = json.loads(path.read_bytes())
        for bad in ([], {}, {**record, "source_date_epoch": True}):
            with self.subTest(bad), self.assertRaisesRegex(RuntimeError, "REBUILD_RECORD_MISMATCH: missing ZIP date"):
                path.write_text(json.dumps(bad), encoding="utf-8")
                self._verify()

    def test_empty_required_file_is_not_enough(self):
        commit = self._stage()
        for name in ("LICENSE", "NOTICE.md", "bin/SOURCE.txt", "bin/RELINK.md", "bin/THIRD_PARTY_NOTICES/index.json",
                     "bin/runtime-manifest.json", "source/Makefile", "source/docs/LINUX_DEVELOPMENT.md",
                     "source/assets/prereq_manifest.json"):
            with self.subTest(name=name):
                path = self.stage / name
                saved = path.read_bytes()
                path.write_bytes(b"")
                (self.root / "portable.zip").unlink()
                self._pack(commit, _EPOCH, _no_runtime_check)
                path.write_bytes(saved)
                with self.assertRaisesRegex(RuntimeError, "REBUILD_MISSING: " + re.escape(name)):
                    self._verify()

    def _check(self, commit, problem=None):
        result = subprocess.run(
            [sys.executable, "-I", "-S", str(TOOLS / "verify_offline_rebuild.py"), "portable.zip",
             "--revision", commit, "--artifact-reference", "pins.json", "--record", "record.json",
             "--source-archive", "sources.zip", "--source-record", "sources.json", "--original-bytes", "original"],
            cwd=self.root, env={**os.environ, "MAKEFLAGS": "-n", "CC": "missing", "PYTHONPATH": str(TOOLS)},
            capture_output=True, text=True)
        output = result.stdout + result.stderr
        if problem:
            self.assertEqual(result.returncode, 1, output)
            self.assertIn(problem, output)
        else:
            self.assertEqual(result.returncode, 0, output)
            self.assertIn("cpu-lle selftest: OK", output)
            self.assertIn(commit, output)

    @nightly_tier
    def test_rebuild_and_launch_from_the_committed_export(self):
        self._check(self._stage(full=True))

    def test_wrong_pin_and_changed_receipts(self):
        commit = self._stage()
        self._check("a" * 40, "REBUILD_SOURCE_MISMATCH")
        for name, key, problem in (("record.json", "sha256sums_sha256", "REBUILD_RECORD_MISMATCH"),
                                   ("sources.json", "manifest_sha256", "REBUILD_SOURCES_MISMATCH")):
            with self.subTest(name=name):
                path = self.root / name
                saved = path.read_bytes()
                path.write_text(json.dumps({**json.loads(saved), key: "0" * 64}), encoding="utf-8")
                self._check(commit, problem)
                path.write_bytes(saved)

    def test_missing_notice_even_when_omitted_from_the_pins(self):
        self._check(self._stage(omit="NOTICE.md"), "REBUILD_MISSING: NOTICE.md")

    def test_missing_prerequisite_notice(self):
        commit = self._stage()
        with zipfile.ZipFile(self.root / "sources.zip", "w") as archive:
            archive.writestr("sources/example.c", b"/* synthetic prerequisite */\n")
        self._check(commit, "SOURCES.txt is missing")

    def test_wrong_source_bytes_with_the_right_notice(self):
        commit = self._stage()
        path = self.root / "sources.zip"
        with zipfile.ZipFile(path) as archive:
            notice = archive.read("sources/SOURCES.txt")
        with zipfile.ZipFile(path, "w") as archive:
            archive.writestr("sources/SOURCES.txt", notice)
            archive.writestr("sources/example.c", b"wrong source")
        self._check(commit, "does not match its pinned size and SHA-256")

    def test_wrong_bundle_receipt(self):
        self._check(self._stage(change=("prereqs/installed.json", b"{}")), "BUNDLE_INVALID")

    def test_synthetic_retail_bytes_inside_a_pinned_file(self):
        self._check(self._stage(change=("source/notes.dat", self.original.read_bytes()[7:100])), "ORIGINAL_BYTES_FOUND")

    def test_synthetic_firmware_inside_a_pinned_prerequisite(self):
        self._check(self._stage(prerequisite=self.original.read_bytes()[9:105]), "ORIGINAL_BYTES_FOUND")

    def test_guest_header_under_a_source_name(self):
        commit = self._stage()
        path = self.root / "portable.zip"
        with zipfile.ZipFile(path) as archive:
            files = [(info, archive.read(info)) for info in archive.infolist()]
        with zipfile.ZipFile(path, "w") as archive:
            for info, data in files:
                if info.filename == "source/assets/prereq_manifest.json":  # one that the ZIP doesn't hold packed
                    data = b"~PSP" + data[4:]
                archive.writestr(info, data)
        self._check(commit, "ARTIFACT_GUEST_CONTENT: source/assets/prereq_manifest.json")

    def test_archived_build_output_is_refused(self):
        (self.source / "build").mkdir(parents=True)
        self._check(self._stage(), "REBUILD_NOT_CLEAN")

    def test_wrong_commit_in_source_notice(self):
        self._check(self._stage(change=("bin/SOURCE.txt", b"  Commit:     other\n")), "REBUILD_SOURCE_MISMATCH")

    def test_missing_manifest(self):
        self._check(self._stage(omit="source/assets/prereq_manifest.json"), "REBUILD_MISSING: source/assets")

    def test_wrong_build_instructions(self):
        self._check(self._stage(change=("source/docs/LINUX_DEVELOPMENT.md", b"make player\n")), "REBUILD_INSTRUCTIONS")

    def test_build_needs_the_documented_command_and_tools(self):
        guide = self.source / "docs/LINUX_DEVELOPMENT.md"
        guide.parent.mkdir(parents=True)
        command = "make CC=gcc GAME_NAME=ci BUILD_DIR=build/slt-check"
        for line, reason in (("make cpu-lle-selftest", "REBUILD_INSTRUCTIONS"),
                             (command + " cpu-lle-selftest-extra", "REBUILD_INSTRUCTIONS"),
                             (command + " cpu-lle-selftest", "REBUILD_TOOL_MISSING: make")):
            guide.write_text(line, encoding="ascii")
            with self.subTest(line=line), tempfile.TemporaryDirectory() as folder, \
                    mock.patch.object(shutil, "which", return_value=None), \
                    mock.patch.object(subprocess, "run", side_effect=AssertionError("make ran without tools")), \
                    self.assertRaisesRegex(RuntimeError, reason):
                rebuild._build(self.source, Path(folder), _STAGE_COMMIT)

    def test_build_needs_every_result_from_make(self):
        command = "make CC=gcc GAME_NAME=ci BUILD_DIR=build/slt-check"
        target = "cpu-lle-selftest"
        success = "cpu-lle selftest: OK"
        guest, program = "cpu_lle_aot_flow_fixture.c", "cpu_lle_selftest.exe"
        profile = f"{_STAGE_COMMIT}-none"

        def make(argv, *, cwd, env, **kwargs):
            self.assertEqual(argv, [*command.split(), target])
            self.assertEqual(cwd, source)
            self.assertEqual({p.name for p in (work / "tools").iterdir()},
                             {"make", "gcc", "as", "ld", "uname", "mkdir", "pkg-config", "python"})
            self.assertEqual(env, {"PATH": str(work / "tools"), "HOME": str(work), "TMPDIR": str(work),
                                   "SR_SOURCE_COMMIT": _STAGE_COMMIT, "LC_ALL": "C"})
            python = work / "tools/python"
            self.assertEqual(python.stat().st_mode & 0o777, 0o700)
            self.assertIn(' -S -B "$@"', python.read_text(encoding="utf-8"))
            build = cwd / "build/slt-check"
            build.mkdir(parents=True)
            for name in (guest, program):
                if name != missing:
                    (build / name).touch()
            stamp = build / f".flight-identity-{profile}"
            stamp.write_text(f"# build profile {identity}\n", encoding="ascii")
            return subprocess.CompletedProcess(argv, status, output + "\n", "")

        for missing, status, output, identity, error in (
                ("", 0, success, profile, None),
                ("", 1, success, profile, "REBUILD_FAILED"),
                ("", 0, success + "?", profile, "REBUILD_FAILED"),
                (guest, 0, success, profile, "REBUILD_FAILED"),
                (program, 0, success, profile, "REBUILD_FAILED"),
                ("", 0, success, "other-none", "REBUILD_IDENTITY")):
            with self.subTest(missing=missing, status=status, output=output, identity=identity), \
                    tempfile.TemporaryDirectory() as folder:
                work = Path(folder)
                source = work / "source"
                (source / "docs").mkdir(parents=True)
                (source / "docs/LINUX_DEVELOPMENT.md").write_text(f"{command} \\\n  {target}\n", encoding="ascii")
                with mock.patch.object(shutil, "which", return_value=sys.executable), \
                        mock.patch.object(subprocess, "run", make), contextlib.redirect_stdout(io.StringIO()) as log:
                    if error:
                        with self.assertRaisesRegex(RuntimeError, error):
                            rebuild._build(source, work, _STAGE_COMMIT)
                    else:
                        rebuild._build(source, work, _STAGE_COMMIT)
                        self.assertEqual(log.getvalue(), success + "\n")

    def test_make_success_without_launch_is_not_a_pass(self):
        self._check(self._stage(), "REBUILD_FAILED")

    def test_offline_filter_is_required_before_verification(self):
        # Keep even the simulated filter in a child. No socket or real filter is needed.
        probe = "from test_stage_install import OfflineRebuildTests; OfflineRebuildTests()._check_filter()"
        result = subprocess.run([sys.executable, "-E", "-S", "-B", "-c", probe], cwd=TOOLS,
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def _check_filter(self):
        argv = ["rebuild", "package", "--revision", _STAGE_COMMIT, "--artifact-reference", "pins",
                "--record", "record", "--source-archive", "sources", "--source-record", "receipt",
                "--original-bytes", "original"]
        numbers = {b"socket": 1, b"connect": 2, b"io_uring_setup": 3}
        for failure in ("platform", "library", "init", "resolve", "rule", "load", None):
            lib = mock.Mock()
            lib.seccomp_init.return_value = 0 if failure == "init" else 1
            lib.seccomp_syscall_resolve_name.side_effect = (lambda name: -1) if failure == "resolve" else numbers.get
            lib.seccomp_rule_add.return_value = int(failure == "rule")
            lib.seccomp_load.return_value = int(failure == "load")
            error = OSError if failure == "library" else None
            platform = "other" if failure == "platform" else "linux"
            with mock.patch.object(sys, "argv", argv), mock.patch.object(sys, "platform", platform), \
                    mock.patch.object(rebuild.ctypes, "CDLL", return_value=lib, side_effect=error), \
                    mock.patch.object(rebuild, "_verify") as verify, contextlib.redirect_stderr(io.StringIO()) as log:
                lib.attach_mock(verify, "verify")
                status = rebuild.main()
                if lib.seccomp_init.called and failure != "init":
                    lib.seccomp_release.assert_called_once()
                if failure:
                    verify.assert_not_called()
                    self.assertEqual(status, 1, failure)
                    self.assertIn("REBUILD_OFFLINE_UNAVAILABLE", log.getvalue())
                else:
                    self.assertEqual(status, 0, log.getvalue())
                    verify.assert_called_once()
                    calls = [call[0] for call in lib.mock_calls]
                    lib.seccomp_init.assert_called_once_with(0x7FFF0000)  # SCMP_ACT_ALLOW
                    self.assertLess(calls.index("seccomp_load"), calls.index("verify"))
                    self.assertCountEqual([call.args[1:] for call in lib.seccomp_rule_add.call_args_list],
                                          [(0x00050000 | rebuild.errno.EPERM, n, 0) for n in numbers.values()])

    def test_network_attempt_in_a_make_child_fails(self):
        recipe = 'cpu-lle-selftest:\n\tpython -c "import socket; socket.create_connection((\'127.0.0.1\', 1))"\n'
        self._check(self._stage(recipe=recipe), "PermissionError: [Errno 1] Operation not permitted")


class OriginalBytesTests(unittest.TestCase):
    """A finished package that holds a run of a game's own bytes is refused by file name (#3907).

    The "disc", the "module" and the package are synthetic: seeded random bytes, no game data."""

    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        rng = random.Random(3907)
        self.disc_bytes = rng.randbytes(9000)
        self.module_bytes = rng.randbytes(5000)
        self.own = rng.randbytes(4000)
        self.disc = self.root / "private" / "disc.iso"
        self.modules = self.root / "private" / "decrypted"
        self.modules.mkdir(parents=True)
        self.disc.write_bytes(self.disc_bytes)
        (self.modules / "module.prx").write_bytes(self.module_bytes)

    def _package(self, content: bytes) -> Path:
        package = Path(tempfile.mkdtemp(dir=self.root))
        (package / "docs").mkdir()
        (package / "docs" / "clean.bin").write_bytes(self.own)
        (package / "docs" / "notes.dat").write_bytes(content)
        return package

    def _scan(self, package: Path, *inputs: Path) -> int:
        files: int = stage_install.scan_original_bytes(package, stage_install.original_input_files(inputs))
        return files

    def _assert_found(self, package: Path, *inputs: Path) -> str:
        with self.assertRaises(stage_install.InstallError) as caught:
            self._scan(package, *inputs)
        message = str(caught.exception)
        self.assertIn("ORIGINAL_BYTES_FOUND: 1 package file(s)", message)
        return message

    def test_a_planted_run_is_found_and_the_same_package_without_it_passes(self):
        clean = self._package(self.own[:777] + self.own[777:2000])
        self.assertEqual(self._scan(clean, self.disc, self.modules), 2)
        for label, run, number in (("disc", self.disc_bytes[4321:4385], 1), ("module", self.module_bytes[1:65], 2)):
            with self.subTest(label):
                message = self._assert_found(self._package(self.own[:777] + run + self.own[777:2000]),
                                             self.disc, self.modules)
                self.assertIn(f"'docs/notes.dat' at offset 777, 64 bytes (original input {number})", message)
                # Public-safe: no path or name of an input, and no bytes.
                for private in ("private", "disc.iso", "module.prx", run.hex()[:16]):
                    self.assertNotIn(private, message)

    def test_a_run_of_64_is_found_at_every_alignment_and_one_of_63_is_not(self):
        # The run's place in the original minus its place in the package takes every value modulo 32.
        self.assertEqual(len({(1000 + 8 * shift - 200 - shift) % 32 for shift in range(33)}), 32)
        for shift in range(33):
            start = 1000 + 8 * shift
            before, after = self.own[:200 + shift], self.own[1000:1300]
            # The bytes beside the run must differ, or the run would be longer than planted.
            self.assertNotEqual(before[-1], self.disc_bytes[start - 1])
            self.assertNotEqual(after[0], self.disc_bytes[start + 64])
            with self.subTest(shift):
                run = self.disc_bytes[start:start + 64]
                self.assertIn(f"at offset {200 + shift}, 64 bytes ",
                              self._assert_found(self._package(before + run + after), self.disc))
                short = run[:63] + bytes([run[63] ^ 1])
                self.assertEqual(self._scan(self._package(before + short + after), self.disc), 2)

    def test_a_run_at_either_end_of_a_file_and_across_a_step_or_batch_is_found(self):
        cases = {
            "both starts": (self.disc_bytes[:64] + self.own[:100]),
            "both ends": (self.own[:100] + self.disc_bytes[-64:]),
            "whole file": self.disc_bytes[300:364],
        }
        with mock.patch.object(stage_install, "_ORIGINAL_STEP_BYTES", 128), \
                mock.patch.object(stage_install, "_ORIGINAL_BATCH_BYTES", 100):
            for label, content in cases.items():
                with self.subTest(label):
                    self._assert_found(self._package(content), self.disc)
            for start in range(96, 160, 9):
                with self.subTest(across_a_step=start):
                    self._assert_found(self._package(self.own[:50] + self.disc_bytes[start:start + 64]), self.disc)

    def test_a_block_shared_first_without_a_run_does_not_hide_the_run_after_it(self):
        block = self.disc_bytes[320:352]
        content = self.own[:32] + block + self.own[64:128] + self.disc_bytes[288:352] + self.own[200:240]
        self.assertIn("at offset 128, ", self._assert_found(self._package(content), self.disc))

    def test_a_block_the_original_holds_twice_is_followed_at_both_places(self):
        block = self.disc_bytes[320:352]
        self.disc.write_bytes(self.module_bytes[:100] + block + self.disc_bytes)
        # At offset 108 the run holds one whole block at a multiple of 32: ``block``.
        self._assert_found(self._package(self.own[:108] + self.disc_bytes[300:364] + self.own[108:200]), self.disc)

    def test_a_hit_in_any_batch_or_group_is_kept_and_a_long_list_ends_with_a_note(self):
        runs = [self.disc_bytes[at:at + 64] for at in (100, 1100, 2100)]
        package = self._package(b"")
        for number, run in enumerate(runs):
            (package / "docs" / f"leak{number}.bin").write_bytes(run + self.own[:64])
        (package / "docs" / "zz.bin").write_bytes(self.own)  # the last batch holds no run
        with mock.patch.object(stage_install, "_ORIGINAL_BATCH_BYTES", 100), \
                self.assertRaisesRegex(stage_install.InstallError, r"ORIGINAL_BYTES_FOUND: 3 ") as caught:
            self._scan(package, self.disc)
        self.assertNotIn("The list ends here", str(caught.exception))
        with mock.patch.object(stage_install, "_ORIGINAL_GROUP_BLOCKS", 2), \
                self.assertRaisesRegex(stage_install.InstallError, r"leak0\.bin'(?s:.*)The list ends here"):
            self._scan(package, self.disc)

    def test_every_run_of_a_file_is_listed_with_its_length(self):
        content = (self.own[:100] + self.disc_bytes[500:600] + self.own[100:200] + self.module_bytes[900:1201]
                   + self.own[200:300])
        with self.assertRaisesRegex(stage_install.InstallError, "ORIGINAL_BYTES_FOUND: 1 ") as caught:
            self._scan(self._package(content), self.disc, self.modules)
        self.assertEqual(str(caught.exception).splitlines()[1:], [
            "  'docs/notes.dat' at offset 100, 100 bytes (original input 1)",
            "  'docs/notes.dat' at offset 300, 301 bytes (original input 2)",
        ])

    def test_a_run_among_many_copies_of_one_block_is_found(self):
        # Every copy has other bytes beside it. Comparing each copy with each took two minutes at this size.
        block, rng = self.disc_bytes[:32], random.Random(5)
        original, content = (b"".join(block + rng.randbytes(32 + odd) for _ in range(count))
                             for odd, count in ((1, 20000), (0, 3000)))
        self.disc.write_bytes(original + self.disc_bytes)
        self.assertEqual(self._scan(self._package(content), self.disc), 2)
        self.assertIn(f"at offset {len(content)}, 64 bytes ",
                      self._assert_found(self._package(content + self.disc_bytes[:64]), self.disc))

    def test_public_tables_and_constant_steps_are_not_a_games_own_bytes(self):
        common = {
            "16-bit ramp": struct.pack("<400H", *range(400)),
            "big-endian 32-bit steps": struct.pack(">64I", *(0x01020304 + 0x10203 * at for at in range(64))),
            "64-bit steps": struct.pack("<32Q", *(0x0102030405060708 + 0x1122334455 * at for at in range(32))),
            "mostly zeros": b"".join(bytes(24) + self.own[at:at + 8] for at in range(0, 80, 8)),
            **stage_install._public_tables(),
        }
        for label, table in common.items():
            for lead in (0, 3):
                with self.subTest(label, lead=lead):
                    self.disc.write_bytes(self.disc_bytes[:501] + table + self.disc_bytes[501:])
                    self.assertEqual(self._scan(self._package(self.own[:300 + lead] + table + self.own[303:]),
                                                self.disc), 2)
                    # The game's own bytes beside the table are still found (a stretch of mostly zeros or of
                    # one step may take up to 8 of them).
                    for own in (table + self.disc_bytes[501:573], self.disc_bytes[429:501] + table):
                        self._assert_found(self._package(self.own[:300 + lead] + own), self.disc)

    def test_a_games_bytes_around_public_data_are_found(self):
        own = bytes((3*i*i + 47*i + 97) % 251 for i in range(64))
        for name, table in stage_install._public_tables().items():
            mid = len(table) // 2
            cases = {
                "before": own + table,
                "after": table + own,
                "both": own[:32] + table + own[32:],
                "inside": table[:mid] + own[:34] + table[mid:],  # its first byte may continue a table by chance
                "in three pieces": own[:11] + table + own[11:22] + table + own[22:33],
                "beside a fragment": own[:32] + table[:32],
            }
            if "inflate.c" in name or name.startswith(("AES Te", "AES Td")):
                # #6372 review. The first byte continues the table at zlib
                # offset 57 or Te0 offset 296, leaving only 63 bytes.
                cases["continued"] = table[:table.index(own[:1], 32)] + own
            for case, run in cases.items():
                if len(run) >= 64:
                    with self.subTest(name=name, case=case):
                        self.disc.write_bytes(run)
                        self._assert_found(self._package(run), self.disc)

    def test_public_data_with_a_few_shared_bytes_beside_it_is_public(self):
        """Two programs built with one library can share its tables and texts, and the next bytes are often the
        same by chance: v0.1.0's packages share up to five with discs that have nothing else of theirs (#6372)."""
        for name, table in stage_install._public_tables().items():
            mid = len(table) // 2
            runs = {
                "cut at both ends": table[1:-1],
                "the next number": table + b"\1\0",
                "padding around it": bytes(4) + table + bytes(1),
                "long padding around it": bytes(700) + table + bytes(700),
            }
            if len(table) >= 128:  # a shorter one has no 32 whole bytes on both sides
                runs["one byte changed"] = table[:mid] + bytes([table[mid] ^ 1]) + table[mid + 1:]
            for case, run in runs.items():
                if len(run) >= 64:
                    with self.subTest(name=name, case=case):
                        self.disc.write_bytes(run)
                        self.assertEqual(self._scan(self._package(run), self.disc), 2)

    def test_a_linker_may_drop_or_reorder_a_librarys_texts(self):
        for name, group in stage_install._library_texts().items():
            texts = [t + bytes(4 - len(t) % 4) for t in group.split(b"\0") if t]
            with self.subTest(name=name):
                for run in [b"".join(reversed(texts)), *(b"".join(texts[:i] + texts[i + 1:]) for i in range(len(texts)))]:
                    if len(run) >= 64:
                        self.disc.write_bytes(run)
                        self.assertEqual(self._scan(self._package(run), self.disc), 2)
                # A text that is not the library's own, among them.
                other = b"Player 2 wins the match in Nagasaki!"
                run = b"".join([*texts[:2], other, *texts[2:]])
                self.disc.write_bytes(run)
                self._assert_found(self._package(run), self.disc)

    def test_filler_cannot_cut_the_start_of_a_table(self):
        # dtoa.c, tens. At some alignments the first block has fewer than
        # eight values. The former scan lost up to 13 bytes at this end.
        own = bytes((3*i*i + 47*i + 97) % 251 for i in range(32))
        table, = (v for k, v in stage_install._public_tables().items() if "dtoa.c, tens" in k)
        for lead in range(32):
            with self.subTest(lead=lead):
                self.disc.write_bytes(table)
                self.assertEqual(self._scan(self._package(self.own[:lead] + table), self.disc), 2)
                self.disc.write_bytes(own + table)
                self._assert_found(self._package(self.own[:lead] + own + table), self.disc)

    def test_aes_with_its_round_constants(self):
        # #6372 reported all 10,280 bytes, including rcon in nk_psp_aes.c.
        source = (TOOLS.parent / "src/core/nk_psp_aes.c").read_text(encoding="utf-8")
        printed = source.split("rcon[] = {")[1].split("};")[0]
        words = [int(w, 16) for w in re.findall(r"0x[0-9a-fA-F]{8}", printed)]
        layout = b"".join(stage_install._aes_tables().values()) + struct.pack("<10I", *words)
        self.disc.write_bytes(layout)
        self.assertEqual(self._scan(self._package(layout), self.disc), 2)
        run = layout[:-20] + bytes((3*i*i + 47*i + 97) % 251 for i in range(32)) + layout[-20:]
        self.disc.write_bytes(run)
        self._assert_found(self._package(run), self.disc)

    def test_newlib_numbers_in_full(self):
        # Newlib mprec.c (tinytens, bigtens, tens) and ef_rem_pio2.c
        # (two_over_pi), blobs 1f534b068e38 and f1191d09f828 in mirror/newlib-cygwin.
        powers = (1e-16, 1e-32, 1e-64, 1e-128, 1e-256, 1e16, 1e32, 1e64, 1e128, 1e256,
                  1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12,
                  1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22, 1e23, 1e24)
        digits = bytes.fromhex(
            "A2F9836E4E441529FC2757D1F534DDC0DB6295993C439041FE5163ABDEBBC561B7246E3A"
            "424DD2E006492EEA09D1921CFE1DEB1CB129A73EE88235F52EBB4484E99C7026B45F7E41"
            "3991D639835339F49C845F8BBDF9283B1FF897FFDE05980FEF2F118B5A0A6D1F6D367ECF"
            "27CB09B74F463F669E5FEA2D7527BAC7EBE5F17B3D0739F78A5292EA6BFB5FB11F8D5D08"
            "56033046FC7B6BABF0CFBC209AF4361DA9E391615EE61B086599855F14A068408DFFD880"
            "4D73273106061556CA73A8C960E27BC08C6B")
        tables = stage_install._public_tables()
        self.assertIn(struct.pack("<35d", *powers), tables.values())
        self.assertIn(struct.pack("<198I", *digits), tables.values())

    def test_the_public_tables_match_their_sources(self):
        # First and last words as the named sources print them.
        words = {
            "dtoa.c, tens": ("<d", 1.0, 1e22),
            "MD5": ("<I", 0xD76AA478, 0xEB86D391),
            "mprec.c": ("<d", 1e-16, 1e24),
            "e_rem_pio2.c, two_over_pi": ("<I", 0xA2F983, 0xC08C6B),
            "ef_rem_pio2.c, two_over_pi": ("<I", 0xA2, 0x6B),
            "ef_rem_pio2.c, npio2_hw": ("<I", 0x3FC90F00, 0x42490F00),
            "e_rem_pio2.c, npio2_hw": ("<I", 0x3FF921FB, 0x404921FB),
            "PIo2": ("<d", 1.57079625129699707031e+00, 2.16741683877804819444e-51),
            "e_pow.c": ("<d", 1.44269504088896338700e+00, -7.02846165095275826516e-09),
            "SHA-256": ("<I", 0x428A2F98, 0xC67178F2),
            "SHA-512": ("<Q", 0x428A2F98D728AE22, 0x6C44198C4A475817),
            "Blowfish": ("<I", 0x243F6A88, 0x3AC372E6),
            "0x04C11DB7": ("<I", 0, 0xB1F740B4),
            "base64": ("<4s", b"ABCD", b"89+/"),
            "zigzag order of": ("<4B", (0, 1, 8, 16), (47, 55, 62, 63)),
            "places of": ("<4B", (0, 1, 5, 6), (57, 58, 62, 63)),
            "every byte reversed": ("<4B", (0, 128, 64, 192), (63, 191, 127, 255)),
            "masks": ("<I", 0, 0xFFFFFFFF),
        }
        tables = stage_install._public_tables()
        for label, (word, first, last) in words.items():
            with self.subTest(label):
                table, = (table for name, table in tables.items() if label in name)
                ends = (table[:struct.calcsize(word)], table[-struct.calcsize(word):])
                self.assertEqual(ends, tuple(struct.pack(word, *(end if isinstance(end, tuple) else (end,)))
                                             for end in (first, last)))
        source = (TOOLS.parent / "src/core/nk_psp_aes.c").read_text(encoding="utf-8")  # the public file, as imported
        for name in (f"{direction}{number}" for direction in ("Te", "Td") for number in range(5)):
            with self.subTest(name):
                numbers, = re.findall(rf"\b{name}\[256\] = \{{(.*?)\}};", source, re.DOTALL)
                printed = [int(word, 16) for word in re.findall(r"0x([0-9a-fA-F]+)", numbers)]
                table, = (table for label, table in tables.items() if label.startswith(f"AES {name} "))
                self.assertEqual(table, struct.pack("<256I", *printed))
        for zeros in range(8):
            crc = [zlib.crc32(bytes([value]) + bytes(zeros), 0xFFFFFFFF) ^ 0xFFFFFFFF for value in range(256)]
            self.assertIn(struct.pack("<256I", *crc), tables.values())

    def test_the_public_tables_are_the_reviewed_ones(self):
        """Each table lets its bytes through the release scan, so a changed or a new one shows here: compare
        it with the public source its label names, byte for byte, before its digest is added."""
        reviewed = (  # the first 16 digits of each table's SHA-256, in the order of _public_tables
            "54163634aebd5768", "2409b5fe45e5ac1c", "08a9923239a5ef5d", "12f3e0576d447eb3", "bcc6da7033d7bd35",
            "da23a731f5cb6c49", "173fc2842cc37c43", "dfe0020bb6f2d7f2", "fbfa46a6e618f71c", "3ba5013cda6edd54",
            "959a3233ba53857d", "0053f121cdcaf9f5", "74ef7306e7452d68", "125cf2084d7eec18", "1b2102001d189daa",
            "7543b37fa53fde2c", "459cb7f92764cf14", "7806668bb0276057", "532a0dcc2bd0e0c8", "4067d216ec38439b",
            "3389c80ad68d015d", "c0d7b4c0af5062f5", "36b8fda0bfb1d93a", "9476220840d3ce82", "ec8e82df4e7a3b3f",
            "906a3584938396dd", "783fb0a44be7670e", "15a0e7628178b3fe", "e8058399671d1308", "09fdc69aa887ac8d",
            "00f9e0a8d0a09aee", "0270bff41cb170c3", "4cf8dc711cd3210d", "c40a9a77ee05e10a", "0f4764044bf2e91e",
            "a9bec6bc6dbfe7e4", "62e6f13b53d67fdd", "663c46f42434e8ef", "9e20fa9f578e4437", "a376766054f7ba10",
            "555a5cf4dd430d6c", "ec3438eea867cafc", "1aef2c040b32bf51", "598d4b26f80c03d6", "2eecc4b8a1581693",
            "e47588a34ad373c5", "8bfd3517a9123f38", "82b863ee154fb4a7", "6e497ba9d0086c60",
        )
        found = {label: hashlib.sha256(table).hexdigest()[:16]
                 for label, table in stage_install._public_tables().items()}
        self.assertEqual({label: digest for label, digest in found.items() if digest not in reviewed}, {})
        self.assertEqual(tuple(found.values()), reviewed)

    def test_the_inflate_messages_are_what_zlib_says(self):
        """Python's zlib refuses five damaged blocks with the five messages, in the order of inflate.c."""
        table, = (table for label, table in stage_install._public_tables().items() if "zlib, inflate.c" in label)
        said = [text.decode("ascii") for text in table.split(b"\0") if text]
        dynamic = "101" + "00000" + "00000" + "0000"  # last block, own codes, the smallest counts
        for text, bits in zip(said, (
            "111",  # a block type that does not exist
            "100" + "0" * 37,  # a stored block whose two lengths do not match
            "101" + "1" * 14,  # own codes, more than there can be
            dynamic + "100" * 4,  # four codes of one bit
            dynamic + "100" * 2 + "000" * 2 + "000",  # a repeat before there is a length
        ), strict=True):
            with self.subTest(text):
                bits = bits.ljust(-(-len(bits) // 8) * 8, "0")
                block = bytes(int(bits[at:at + 8][::-1], 2) for at in range(0, len(bits), 8))
                with self.assertRaisesRegex(zlib.error, f"{text}$"):
                    zlib.decompress(block + bytes(8), -15)

    def test_the_deflate_tables_read_and_write_what_zlib_does(self):
        """zlib's own stream of fixed codes, decoded with inflate's tables and written again with deflate's, gives
        the text and the same bits. The text has every byte value and every class of lengths and distances."""
        tables = stage_install._public_tables()

        def rows(name: str, word: str) -> list[tuple[int, ...]]:
            table, = (table for label, table in tables.items() if label.endswith(f", {name})"))
            return list(struct.iter_unpack(word, table))
        literals, distances = rows("lenfix", "<BBH"), rows("distfix", "<BBH")
        codes, distance_codes = rows("static_ltree", "<2H"), rows("static_dtree", "<2H")
        length_bases, distance_bases = ([base for base, in rows(name, "<H") if base] for name in ("lbase", "dbase"))
        rng = random.Random(1951)
        text = bytearray(rng.choices(range(144), k=33000))  # of 8 bits each, so that no block is stored
        for length in range(3, 259):
            text += bytes([length & 0xFF]) + rng.randbytes(8)
            for _byte in range(length):
                text.append(text[-distance_bases[length % 30]])
        packer = zlib.compressobj(9, zlib.DEFLATED, -15, 9, zlib.Z_FIXED)
        packed = packer.compress(bytes(text)) + packer.flush()
        bits, at, written, size = int.from_bytes(packed, "little"), 0, 0, 0

        def take(count: int) -> int:
            nonlocal at
            at += count
            taken: int = bits >> at - count & (1 << count) - 1
            return taken

        def put(value: int, count: int) -> None:
            nonlocal written, size
            written |= value << size
            size += count
        found = bytearray()
        classes: tuple[set[int], set[int]] = (set(), set())
        last = 0
        while not last:
            last = take(1)
            self.assertEqual(take(2), 1)  # a block of fixed codes
            put(last | 1 << 1, 3)
            operation = 0
            while operation != 96:  # the end of the block
                operation, count, value = literals[bits >> at & 511]
                take(count)
                if operation == 0:
                    found.append(value)
                if operation in (0, 96):
                    put(*codes[value if operation == 0 else 256])
                    continue
                self.assertEqual(operation & 0xF0, 16)
                length = value + take(operation & 15)
                far, count, base = distances[bits >> at & 31]
                take(count)
                distance = base + take(far & 15)
                for _byte in range(length):
                    found.append(found[-distance])
                length_class, distance_class = bisect.bisect(length_bases, length) - 1, bisect.bisect(
                    distance_bases, distance) - 1
                self.assertEqual((length_bases[length_class], distance_bases[distance_class]), (value, base))
                classes[0].add(length_class)
                classes[1].add(distance_class)
                put(*codes[257 + length_class])
                put(length - value, operation & 15)
                put(*distance_codes[distance_class])
                put(distance - base, far & 15)
        self.assertEqual(found, text)
        self.assertEqual(written, bits & (1 << at) - 1)
        self.assertEqual((len(set(text)), len(classes[0]), len(classes[1])), (256, 29, 30))

    def test_filler_both_sides_share_is_not_a_run(self):
        fillers = {
            "zeros": bytes(256),
            "one byte": b"\xff" * 256,
            "four bytes": b"\x12\x34\x56\x78" * 64,
            "sixteen bytes": bytes(range(65, 81)) * 16,
            "a ramp": bytes(range(256)),
            "small integers": b"".join(struct.pack("<I", value % 5) for value in range(64)),
        }
        for label, filler in fillers.items():
            with self.subTest(label):
                self.disc.write_bytes(self.disc_bytes[:500] + filler + self.disc_bytes[500:])
                package = self._package(self.own[:300] + filler + self.own[300:])
                self.assertEqual(self._scan(package, self.disc), 2)
                # Filler beside a planted run does not hide it.
                self._assert_found(self._package(filler + self.disc_bytes[600:664] + filler), self.disc)

    @staticmethod
    def _picture(rng: random.Random, size: int) -> bytes:
        """An 8-bit picture with 7 palette entries: spans of one colour, each 1 to 12 pixels long."""
        picture = bytearray()
        while len(picture) < size:
            picture += bytes([rng.randrange(7)]) * rng.randint(1, 12)
        return bytes(picture[:size])

    def _assert_long_run_found(self, data: bytes) -> None:
        """``data`` is found whole and as any 1 KiB of it, at even and odd places, with its extent."""
        self.disc.write_bytes(self.disc_bytes[:501] + data + self.disc_bytes[501:])
        for lead, piece in ((300, data), (307, data), (0, data[777:777 + 1024]), (331, data[5001:5001 + 1024])):
            with self.subTest(lead=lead, size=len(piece)):
                message = self._assert_found(self._package(self.own[:lead] + piece + self.own[400:500]), self.disc)
                (offset, length), = re.findall(r"at offset (\d+), (\d+) bytes", message)
                # Up to 31 bytes at an end may stay unlisted, and a chance match beside it may be listed.
                self.assertLessEqual(abs(int(offset) - lead), 40)
                self.assertLessEqual(abs(int(offset) + int(length) - lead - len(piece)), 40)
        copy = self._package(b"")
        shutil.copy(self.disc, copy / "docs" / "copy.bin")
        self._assert_found(copy, self.disc)

    def test_a_long_picture_of_seven_palette_entries_is_found(self):
        self._assert_long_run_found(self._picture(random.Random(1), 1 << 15))

    def test_a_long_mask_of_two_values_is_found_also_in_a_copy_of_the_input(self):
        mask = bytes(random.Random(2).choices((0, 255), k=1 << 15))
        self._assert_long_run_found(mask)
        self.disc.write_bytes(mask)
        self._assert_found(self._package(mask), self.disc)

    def test_a_long_table_of_small_32_bit_numbers_is_found(self):
        rng = random.Random(3)
        self._assert_long_run_found(struct.pack("<8192I", *(rng.randrange(256) for _ in range(8192))))

    def test_a_long_run_with_flat_parts_or_across_a_step_or_group_is_found(self):
        rng = random.Random(4)
        flat = b"".join(bytes(rng.choices((0, 255), k=200)) + bytes(448) for _ in range(6))
        self.disc.write_bytes(self.disc_bytes[:77] + flat + self.disc_bytes[77:])
        package = self._package(self.own[:45] + flat + self.own[45:])
        self._assert_found(package, self.disc)
        with mock.patch.object(stage_install, "_ORIGINAL_STEP_BYTES", 256):
            self._assert_found(package, self.disc)
        with mock.patch.object(stage_install, "_ORIGINAL_GROUP_BLOCKS", 40):
            self._assert_found(package, self.disc)

    def test_the_shortest_long_run_is_found_with_its_flat_part_in_the_middle(self):
        # Neither half says enough alone, so the run is found only when both sides of the flat part join.
        rng = random.Random(8)
        run = bytes(rng.choices((1, 2, 3), k=288)) + bytes(448) + bytes(rng.choices((1, 2, 3), k=288))
        self.assertEqual(len(run), 1024)
        self.disc.write_bytes(self.disc_bytes[:501] + run + self.disc_bytes[501:])
        for lead in (320, 333, 351):
            with self.subTest(lead):
                self._assert_found(self._package(self.own[:lead] + run + self.own[400:]), self.disc)

    def _assert_simple_data_found(self, data: bytes) -> None:
        """``data`` is found whole, with its blocks at multiples of 32 of the package file and beside them."""
        self.disc.write_bytes(self.disc_bytes[:501] + data + self.disc_bytes[501:])
        for lead in (64, 77):
            with self.subTest(lead):
                self._assert_found(self._package(self.own[:lead] + data + self.own[400:500]), self.disc)

    @staticmethod
    def _rows(width: int, rows: list[list[tuple[int, int, bytes]]]) -> bytes:
        """An RGBA picture, transparent but for each row's areas (first pixel, end, colour)."""
        picture = bytearray(4 * width * len(rows))
        for y, areas in enumerate(rows):
            for first, end, colour in areas:
                picture[4 * (y * width + first):4 * (y * width + end)] = colour * (end - first)
        return bytes(picture)

    def test_a_white_shape_in_wide_empty_margins_is_found(self):
        half = [math.isqrt(max(0, 90 ** 2 - (y - 256) ** 2)) for y in range(512)]
        self._assert_simple_data_found(self._rows(512, [[(256 - w, 256 + w, b"\xff" * 4)] for w in half]))

    def test_a_picture_of_flat_shapes_is_found(self):
        rng = random.Random(21)
        rows: list[list[tuple[int, int, bytes]]] = [[] for _ in range(256)]
        for _ in range(12):
            left, top, size = rng.randrange(200), rng.randrange(200), rng.randint(20, 56)
            slope, colour = rng.randint(1, 3), rng.choice([rng.randbytes(3) + b"\xff" for _ in range(6)])
            for y in range(size):
                rows[top + y].append((left, left + max(1, size - y // slope), colour))
        self._assert_simple_data_found(self._rows(256, rows))

    def _spans(self, seed: int, values: int, shortest: int, longest: int, size: int) -> bytes:
        rng, data = random.Random(seed), bytearray()
        while len(data) < size:
            data += bytes([rng.randrange(values)]) * rng.randint(shortest, longest)
        return bytes(data)

    def test_a_map_of_wide_spans_is_found(self):
        self._assert_simple_data_found(self._spans(22, 2, 32, 90, 60000))

    def test_a_map_in_the_colours_of_a_public_table_is_found(self):
        """Deflate's distance codes are long stretches of 12, 13, 14 and 15. A map in these colours is found with
        the list as it is, and also if such a table were on it."""
        spans = bytes(value + 12 for value in self._spans(24, 4, 32, 90, 60000))
        self._assert_simple_data_found(spans)
        table = b"".join(bytes([value]) * 64 for value in range(12, 16))
        blocks = frozenset(table[at:at + 32] for at in range(len(table) - 31))
        with (mock.patch.object(stage_install, "_public_blocks", lambda: blocks),
              mock.patch.object(stage_install, "_public_values", lambda: re.compile(re.escape(table)))):
            self._assert_simple_data_found(spans)

    def test_an_8_bit_picture_of_one_colour_spans_is_found(self):
        self._assert_simple_data_found(self._spans(23, 9, 32, 64, 30000))

    def test_short_gradients_are_found_from_4096_bytes(self):
        rng = random.Random(24)
        gradients = b"".join(bytes((start + step * at) & 0xFF for at in range(32))
                             for start, step in ((rng.randrange(256), rng.randrange(1, 256)) for _ in range(400)))
        self._assert_simple_data_found(gradients)
        self._assert_simple_data_found(gradients[:4224])
        self.disc.write_bytes(self.disc_bytes[:501] + gradients[:3968] + self.disc_bytes[501:])
        self.assertEqual(self._scan(self._package(self.own[:64] + gradients[:3968] + self.own[400:]), self.disc), 2)

    def test_enlarged_pixel_art_in_whole_blocks_is_found(self):
        # Every 32-byte block at a multiple of 32 is one colour here, so only the edges between blocks tell.
        rng = random.Random(25)
        colours = [rng.randbytes(3) + b"\xff" for _ in range(4)]
        rows = [b"".join(rng.choice(colours) * 8 for _ in range(16)) * 8 for _ in range(16)]
        self._assert_simple_data_found(b"".join(rows))

    def test_small_simple_pictures_count_together(self):
        icons = [self._spans(30 + number, 5, 33, 70, 1000) for number in range(12)]
        self.disc.write_bytes(b"".join(self.disc_bytes[at * 70:at * 70 + 70] + icon for at, icon in enumerate(icons)))
        package = self._package(b"".join(self.own[at * 70:at * 70 + 70] + icon for at, icon in enumerate(icons)))
        with self.assertRaisesRegex(stage_install.InstallError, "ORIGINAL_BYTES_FOUND: 1 ") as caught:
            self._scan(package, self.disc)
        self.assertEqual(len(str(caught.exception).splitlines()) - 1, len(icons))
        # One of them, however often the package holds it, says too little.
        rng = random.Random(29)
        self.assertEqual(self._scan(self._package(b"".join(rng.randbytes(70) + icons[0] for _ in range(150))),
                                    self.disc), 2)

    def test_short_pieces_between_flat_parts_all_count(self):
        rng = random.Random(26)
        self._assert_simple_data_found(b"".join(bytes(rng.choices(range(1, 6), k=20)) + bytes(40) for _ in range(25)))

    def test_a_long_run_is_listed_whole_when_other_bytes_lie_near_its_end(self):
        rng = random.Random(27)
        run = bytes(rng.choices((1, 2, 3), k=900)) + self.module_bytes[:32] + bytes(rng.choices((1, 2, 3), k=92))
        self.disc.write_bytes(self.disc_bytes[:501] + run + self.disc_bytes[501:])
        message = self._assert_found(self._package(self.own[:320] + run + self.own[400:]), self.disc)
        self.assertIn("at offset 320, 1024 bytes ", message)

    def test_a_mixed_run_counts_from_512_bytes(self):
        for pieces, found in ((7, False), (9, True)):
            run = b"".join(self.module_bytes[at * 40:at * 40 + 40] + bytes(24) for at in range(pieces))
            self.disc.write_bytes(self.disc_bytes[:501] + run + self.disc_bytes[501:])
            package = self._package(self.own[:320] + run + self.own[400:])
            with self.subTest(size=len(run)):
                if found:
                    self._assert_found(package, self.disc)
                else:
                    self.assertEqual(self._scan(package, self.disc), 2)

    def test_long_filler_and_other_pictures_of_the_same_colours_are_not_a_run(self):
        distance_codes = [0, 1, 2, 3] + [code for code in range(4, 16) for _ in range(1 << (code // 2 - 1))]
        fillers = {
            "zeros": bytes(5000),
            "one pattern of 16": bytes((0, 0, 0, 255) * 3 + (255, 255, 0, 9)) * 300,
            "a pattern of 24": (bytes(12) + b"\xff" * 12) * 200,
            "a checkerboard": (b"\xff" * 32 + b"\xc0" * 32) * 80,
            "zeros around single bytes": b"".join(bytes(600) + bytes([value]) for value in range(1, 9)),
            "powers of two": bytes(900) + struct.pack("<64Q", *(1 << bit for bit in range(64))) + bytes(900),
            "floats 0 to 255": struct.pack("<256f", *range(256)),
            "DEFLATE distance codes (RFC 1951)": bytes(900) + bytes(distance_codes) + bytes(900),
            "public tables": b"".join(stage_install._public_tables().values()),
            "number ramps": b"".join(struct.pack("<600H", *range(at * 997, at * 997 + 600)) + bytes(40)
                                     for at in range(9)),
            "32-bit steps": struct.pack("<2000I", *range(0, 18000, 9)),
        }
        for label, filler in fillers.items():
            with self.subTest(label):
                self.disc.write_bytes(self.disc_bytes[:501] + filler + self.disc_bytes[501:])
                self.assertEqual(self._scan(self._package(self.own[:300] + filler + self.own[300:]), self.disc), 2)
        self.disc.write_bytes(self._picture(random.Random(5), 1 << 16))
        self.assertEqual(self._scan(self._package(self._picture(random.Random(6), 1 << 16)), self.disc), 2)

    def test_a_picture_of_few_colours_beside_a_public_table_is_still_found(self):
        """No 64 bytes of it say anything, so only the rule for long runs reports it. A table beside it is left
        out there, and nothing else is."""
        picture = self._picture(random.Random(8), 1500)
        for label, table in stage_install._public_tables().items():
            for order, run in (("table first", table + picture), ("picture first", picture + table)):
                with self.subTest(label, order=order):
                    self.disc.write_bytes(self.disc_bytes[:501] + run + self.disc_bytes[501:])
                    self._assert_found(self._package(self.own[:300] + run + self.own[300:]), self.disc)

    def test_bytes_of_a_zip_outside_its_entries_are_scanned(self):
        leak = self.disc_bytes[1000:2000]
        plain = io.BytesIO()
        with zipfile.ZipFile(plain, "w") as archive:
            archive.writestr("assets/", b"")
            archive.writestr("assets/own.bin", self.own)
        packed = plain.getvalue()
        commented, folder = io.BytesIO(packed), io.BytesIO()
        with zipfile.ZipFile(commented, "a") as archive:
            archive.comment = leak
        with zipfile.ZipFile(folder, "w") as archive:
            archive.writestr("own.bin", self.own)
            archive.writestr(zipfile.ZipInfo("assets/"), leak)
        directory = packed.index(b"PK\x01\x02")
        end = bytearray(packed[directory:])
        struct.pack_into("<I", end, len(end) - 6, directory + len(leak))  # where the central directory starts
        package = self.root / "app.apk"
        for label, content in {"clean": packed, "before the first entry": leak + packed,
                               "signing block": packed[:directory] + leak + bytes(end),
                               "comment": commented.getvalue(), "folder entry": folder.getvalue()}.items():
            with self.subTest(label):
                package.write_bytes(content)
                if label == "clean":
                    self.assertEqual(self._scan(package, self.disc), 1)
                else:
                    self.assertIn("(archive bytes outside the entries, from ", self._assert_found(package, self.disc))

    def test_a_link_or_device_in_a_tar_is_refused_not_left_out(self):
        package = self.root / "out.tar.gz"
        for kind in (tarfile.SYMTYPE, tarfile.LNKTYPE, tarfile.CHRTYPE, tarfile.FIFOTYPE):
            with self.subTest(kind):
                with tarfile.open(package, "w:gz") as tar:
                    own = tarfile.TarInfo("own.bin")
                    own.size = len(self.own)
                    tar.addfile(own, io.BytesIO(self.own))
                    entry = tarfile.TarInfo("docs/entry")
                    entry.type, entry.linkname = kind, "own.bin"
                    tar.addfile(entry)
                with self.assertRaisesRegex(stage_install.InstallError,
                                            "ORIGINAL_BYTES_PACKAGE_UNREADABLE: 'docs/entry' is not a regular file"):
                    self._scan(package, self.disc)

    @staticmethod
    def _encrypted(name: bytes, decrypted: bytes, payload: bytes, *, outer: bool = False,
                   data_size: int = 0, compressed: bool = False) -> bytes:
        """A synthetic encrypted module: a ``~PSP`` header for ``decrypted`` in front of random bytes.
        ``data_size`` is the size of the encrypted data, before the module is unpacked if it is ``compressed``."""
        header = bytearray(0x150)
        header[:4], header[0x0A:0x0A + len(name)] = b"~PSP", name
        struct.pack_into("<H", header, 0x06, compressed)
        struct.pack_into("<I", header, 0x28, len(decrypted))
        struct.pack_into("<I", header, 0xB0, data_size)
        return (b"~SCE" + struct.pack("<I", 0x40) + bytes(0x38) if outer else b"") + bytes(header) + payload

    def test_every_encrypted_module_needs_its_decrypted_one(self):
        first = b"\x7fELF" + self.module_bytes[:900] + b"sceFirst\0"
        second = b"\x7fELF" + self.module_bytes[900:2000] + b"sceSecond\0"
        third = b"\x7fELF" + self.module_bytes[2000:2900] + b"sceThird\0"  # as long as the first one
        self.assertEqual(len(first), len(third))
        inputs = {
            "a.prx": self._encrypted(b"sceFirst", first, self.disc_bytes[:500]),
            "b.prx": self._encrypted(b"sceSecond", second, self.disc_bytes[500:900], outer=True),
        }
        cases: dict[str, tuple[dict[str, bytes], str | None]] = {
            "both": ({"1.elf": first, "2.elf": second}, None),
            "an unrelated one": ({"3.elf": third}, "2 .*number 1, 2 of its 2 "),
            "the first": ({"1.elf": first, "3.elf": third}, "1 .*number 2 of its 2 "),
            "the ~SCE one": ({"2.elf": second, "3.elf": third}, "1 .*number 1 of its 2 "),
            "another version": ({"1.elf": first + bytes(4), "2.elf": second}, "1 .*number 1 of its 2 "),
            "none": ({}, "2 .*number 1, 2 of its 2 "),
            "a header without a name": ({"1.elf": first, "2.elf": second,
                                         "c.prx": self._encrypted(b"", first, b"")}, "1 .*number 3 of its 3 "),
        }
        for label, (decrypted, refusal) in cases.items():
            with self.subTest(label):
                folder = Path(tempfile.mkdtemp(dir=self.root))
                for name, content in {**inputs, **decrypted}.items():
                    (folder / name).write_bytes(content)
                if refusal is None:
                    self.assertEqual(len(stage_install.original_input_files([folder])), 4)
                    continue
                with self.assertRaisesRegex(stage_install.InstallError, "ORIGINAL_BYTES_INPUT_ENCRYPTED: original "
                                            f"input 1 holds {refusal}") as caught:
                    stage_install.original_input_files([folder])
                for private in ("a.prx", "b.prx", "sceFirst", "sceSecond", str(folder)):
                    self.assertNotIn(private, str(caught.exception))

    def test_a_decrypted_module_may_have_the_size_of_the_encrypted_data(self):
        """#5989: what is not compressed is written at the size of the data (0xB0), whatever the header calls
        the module's size (0x28)."""
        module = b"\x7fELF" + self.module_bytes[:900] + b"sceOne\0"
        padded = module + bytes(16)
        for label, compressed, written, refused in (
                ("the header's size", False, module, False), ("the data's size", False, padded, False),
                ("neither", False, module + bytes(8), True),
                # The data of a compressed module is no module yet, so its size says nothing.
                ("the data's size, compressed", True, padded, True)):
            with self.subTest(label):
                folder = Path(tempfile.mkdtemp(dir=self.root))
                (folder / "a.prx").write_bytes(self._encrypted(b"sceOne", module, self.disc_bytes[:500],
                                                               data_size=len(padded), compressed=compressed))
                (folder / "a.elf").write_bytes(written)
                if refused:
                    with self.assertRaisesRegex(stage_install.InstallError, "ORIGINAL_BYTES_INPUT_ENCRYPTED"):
                        stage_install.original_input_files([folder])
                else:
                    self.assertEqual(len(stage_install.original_input_files([folder])), 2)

    def test_a_note_that_names_both_files_ties_a_copy_of_any_size_to_its_module(self):
        """#5989: the checksum note beside a copy names the encrypted file, so the header's sizes do not matter.
        A note about another file, or one whose copy has changed, ties nothing."""
        module = b"\x7fELF" + self.module_bytes[:900] + b"sceOne\0"
        encrypted = self._encrypted(b"sceOne", module + bytes(32), self.disc_bytes[:500], compressed=True)
        other = self._encrypted(b"sceOther", module, self.disc_bytes[500:900])
        source, copy, another = (hashlib.sha256(data).hexdigest() for data in (encrypted, module, self.own))
        for label, note, content, refused in (
                ("no note", None, module, True), ("both files", (source, copy), module, False),
                ("another encrypted file", (another, copy), module, True),
                ("another copy", (source, another), module, True),
                ("a changed copy", (source, copy), module + bytes(4), True),
                # Too short to hold a run of 64 bytes, so the scan would leave it out.
                ("a copy of 5 bytes", (source, hashlib.sha256(b"\x7fELF\0").hexdigest()), b"\x7fELF\0", True)):
            with self.subTest(label):
                folder = Path(tempfile.mkdtemp(dir=self.root))
                (folder / "a.prx").write_bytes(encrypted)
                (folder / "a.elf").write_bytes(content)
                if note is not None:
                    (folder / "a.elf.source").write_bytes("sha256:{} sha256:{}\n".format(*note).encode("ascii"))
                if refused:
                    with self.assertRaisesRegex(stage_install.InstallError, "holds 1 encrypted"):
                        stage_install.original_input_files([folder])
                    continue
                self.assertEqual([path.name for _number, path in stage_install.original_input_files([folder])],
                                 ["a.elf", "a.prx"])
                # It speaks for that one module only.
                (folder / "b.prx").write_bytes(other)
                with self.assertRaisesRegex(stage_install.InstallError, "holds 1 encrypted .*number 2 of its 2 "):
                    stage_install.original_input_files([folder])

    def test_an_input_that_would_prove_nothing_is_refused(self):
        empty = self.root / "empty"
        empty.mkdir()
        compressed = self.root / "game.cso"
        compressed.write_bytes(b"CISO" + self.disc_bytes)
        zipped = self.root / "game.zip"
        zipped.write_bytes(b"PK\x03\x04" + self.disc_bytes)
        encrypted = self.root / "module.prx"
        encrypted.write_bytes(b"~PSP" + self.module_bytes)
        only_encrypted, only_records = self.root / "encrypted", self.root / "records"
        only_encrypted.mkdir()
        shutil.copy(encrypted, only_encrypted)
        only_records.mkdir()
        (only_records / "manifest.json").write_text(json.dumps({"schema_version": 1, "id": "x" * 64}), encoding="utf-8")
        outer, cut = self.root / "outer.prx", self.root / "cut.prx"
        outer.write_bytes(self._encrypted(b"sceOne", b"", self.module_bytes, outer=True))
        cut.write_bytes(b"~SCE")
        only_outer = self.root / "outer"
        only_outer.mkdir()
        shutil.copy(outer, only_outer)
        cases = {
            "~SCE module": (outer, "ORIGINAL_BYTES_INPUT_ENCRYPTED: original input 2"),
            "folder of ~SCE modules": (only_outer, "ORIGINAL_BYTES_INPUT_ENCRYPTED: original input 2"),
            "a cut ~SCE module": (cut, "ORIGINAL_BYTES_INPUT_ENCRYPTED: original input 2"),
            "encrypted module": (encrypted, "ORIGINAL_BYTES_INPUT_ENCRYPTED: original input 2"),
            "folder of encrypted modules": (only_encrypted, "ORIGINAL_BYTES_INPUT_ENCRYPTED: original input 2"),
            "folder of the project's records": (only_records, "ORIGINAL_BYTES_INPUT_EMPTY: original input 2"),
            "missing": (self.root / "missing.iso", "ORIGINAL_BYTES_INPUT_UNREADABLE: original input 2"),
            "empty folder": (empty, "ORIGINAL_BYTES_INPUT_EMPTY: original input 2"),
            "compressed disc": (compressed, "ORIGINAL_BYTES_INPUT_COMPRESSED: original input 2"),
            "zip": (zipped, "ORIGINAL_BYTES_INPUT_COMPRESSED: original input 2"),
        }
        for label, (given, refusal) in cases.items():
            with self.subTest(label), self.assertRaisesRegex(stage_install.InstallError, refusal) as caught:
                stage_install.original_input_files([self.disc, given])
            self.assertNotIn(str(given), str(caught.exception))
        shutil.copy(compressed, self.modules)
        with self.assertRaisesRegex(stage_install.InstallError, "ORIGINAL_BYTES_INPUT_COMPRESSED: original input 1"):
            stage_install.original_input_files([self.modules])
        with self.assertRaisesRegex(stage_install.InstallError, "ORIGINAL_BYTES_INPUT_EMPTY"):
            stage_install.scan_original_bytes(self._package(b""), [])

    def test_a_folder_that_cannot_be_listed_is_refused_not_left_out(self):
        (self.modules / "more").mkdir()
        real = os.scandir

        def scandir(path):
            if Path(path).name == "more":
                raise PermissionError(13, "denied", str(path))
            return real(path)
        with mock.patch.object(os, "scandir", scandir), \
                self.assertRaisesRegex(stage_install.InstallError,
                                       r"ORIGINAL_BYTES_INPUT_UNREADABLE: original input 1 \(PermissionError\)$"):
            stage_install.original_input_files([self.modules])

    def test_a_titles_folder_may_keep_the_encrypted_module_and_the_projects_records(self):
        record = json.dumps({"schema_version": 1, "modules": [self.own[:40].hex()]})
        (self.modules / "manifest.json").write_text(record, encoding="utf-8")
        (self.modules / "data.json").write_text(json.dumps([self.own[40:80].hex()]), encoding="utf-8")
        module = b"\x7fELF" + self.module_bytes + b"sceOne\0"
        (self.modules / "encrypted.prx").write_bytes(self._encrypted(b"sceOne", module, self.disc_bytes[:500]))
        (self.modules / "module.prx").write_bytes(module)
        self.assertEqual(self._scan(self._package(record.encode()), self.modules), 2)
        for content in (self.own[40:80].hex().encode(), self.disc_bytes[100:200], self.module_bytes[:64]):
            self._assert_found(self._package(content), self.modules)

    def test_the_checksum_note_beside_a_decrypted_copy_is_left_out_and_nothing_else_named_so(self):
        """#5583: a decrypted copy's note holds the copy's SHA-256, and so does the enhancement
        declaration that every release carries. That is 64 shared bytes, and none is the game's."""
        copy, disc = (hashlib.sha256(data).hexdigest() for data in (self.module_bytes, self.disc_bytes))
        note = f"sha256:{disc} sha256:{copy}\n".encode("ascii")
        self.assertEqual(len(note), stage_install._DECRYPTED_COPY_NOTE_BYTES)
        declaration = self._package(json.dumps({"executable_sha256": copy}).encode("ascii"))
        written = self.modules / "module.prx.source"
        written.write_bytes(note)
        self.assertEqual(self._scan(declaration, self.disc, self.modules), 2)
        # Anything beside the two checksums, or another file's checksum, and the file counts.
        game = self.disc_bytes[:100]
        for content in (note + game, game + note, note + note, note + b"\n", note + b" " * 5000, note.strip(),
                        note.upper(), note.replace(b"\n", b"\r\n"), note.replace(b"sha256", b"sha512"),
                        f"sha256:{copy} sha256:{disc}\n".encode("ascii"), copy.encode("ascii"), game):
            with self.subTest(content=content[:20], length=len(content)):
                written.write_bytes(content)
                self.assertIn(written, self._inputs())
        written.write_bytes(note + game)
        self._assert_found(declaration, self.modules)

    def test_a_note_without_its_own_copy_counts_as_an_input(self):
        """A game's own file could be named and look like a note. Without the copy that it names nothing
        tells it apart, so it is compared."""
        copy, disc = (hashlib.sha256(data).hexdigest() for data in (self.module_bytes, self.disc_bytes))
        note = f"sha256:{disc} sha256:{copy}\n".encode("ascii")
        for name in ("x.source", "other.prx.source", "module.prx.SOURCE", "module.source", "module.prx.source.source"):
            with self.subTest(name):
                stray = self.modules / name
                stray.write_bytes(note)
                self.assertIn(stray, self._inputs())
                self._assert_found(self._package(copy.encode("ascii")), self.disc, self.modules)
                stray.unlink()
        # Given by itself, as a file, a note is an input like any other.
        written = self.modules / "module.prx.source"
        written.write_bytes(note)
        self.assertEqual([path for _number, path in stage_install.original_input_files([written])], [written])

    def test_a_linked_note_counts_as_an_input(self):
        copy = hashlib.sha256(self.module_bytes).hexdigest()
        note = self.root / "note"
        note.write_bytes(f"sha256:{copy} sha256:{copy}\n".encode("ascii"))
        link = self.modules / "module.prx.source"
        try:
            link.symlink_to(note)
        except OSError:
            self.skipTest("this host cannot create a symbolic link")
        self.assertIn(link, self._inputs())

    @unittest.skipUnless(hasattr(os, "mkfifo"), "this host has no named pipes")
    def test_a_pipe_is_no_note(self):
        pipe = self.modules / "module.prx.source"
        os.mkfifo(pipe)  # opening it would wait for a writer
        self.assertFalse(stage_install._is_project_record(pipe))

    def _inputs(self) -> list[Path]:
        return [path for _number, path in stage_install.original_input_files([self.modules])]

    def test_a_linked_folder_in_an_input_is_refused_not_left_out(self):
        try:
            (self.modules / "more").symlink_to(self.root / "private", target_is_directory=True)
        except OSError:
            self.skipTest("this host cannot create a symbolic link")
        with self.assertRaisesRegex(stage_install.InstallError, "ORIGINAL_BYTES_INPUT_LINK: original input 1"):
            stage_install.original_input_files([self.modules])

    def _stage(self, leak: bytes) -> tuple[Path, Path]:
        """A stage and its reference that agree on every file, so only the scan can see the leak."""
        side = Path(tempfile.mkdtemp(dir=self.root))
        stage = _make_stage(side / "stage", reverse=False, mtime=1_700_000_000)
        (stage / "docs").mkdir(exist_ok=True)
        (stage / "docs" / "notes.dat").write_bytes(self.own[:777] + leak + self.own[777:])
        return stage, _reference_pins(stage, side / "pins.json")

    def test_both_archive_writers_scan_the_closed_archive_and_do_not_finish_on_a_hit(self):
        for kind, name in (("zip", "out.zip"), ("tar", _TAR_NAME)):
            for leak in (b"", self.module_bytes[100:164]):
                with self.subTest(kind, leak=bool(leak)):
                    stage, pins = self._stage(leak)
                    out = pins.parent / "out" / name
                    options: dict = {"source_date_epoch": _EPOCH, "verify_runtime": _no_runtime_check,
                                     "artifact_reference": pins, "original_bytes": [self.disc, self.modules]}
                    if kind == "tar":
                        options["executable"] = _programs_by_name(stage)
                    writer = stage_install.write_portable_tar if kind == "tar" else stage_install.write_portable_zip
                    if leak:
                        with self.assertRaisesRegex(stage_install.InstallError,
                                                    r"ORIGINAL_BYTES_FOUND: 1 (?s:.*)docs/notes\.dat' at offset 777, "):
                            writer(stage, out, **options)
                        self.assertEqual(list(out.parent.iterdir()), [])
                    else:
                        writer(stage, out, **options)
                        self.assertTrue(out.is_file())
                        self.assertGreater(self._scan(out, self.disc, self.modules), 2)

    def test_both_release_recipes_stop_without_an_original_input_unless_the_skip_is_set(self):
        recipe = (stage_install.ROOT / "docs" / "PREVIEW_RELEASE.md").read_text(encoding="utf-8")
        for writer, given, steps in (
            ("--portable-zip $Zip", "@OriginalInputs",
             ("$OriginalInputs = @()\n", "$SkipOriginalBytesScan = $false\n",
              "if ($OriginalInputs.Count -eq 0 -and -not $SkipOriginalBytesScan) {\n    throw ")),
            ('--portable-tar "$OUT', '"${ORIGINAL_INPUTS[@]}"',
             ("ORIGINAL_INPUTS=()\n", "SKIP_ORIGINAL_BYTES_SCAN=0\n",
              'if [ "${#ORIGINAL_INPUTS[@]}" -eq 0 ] && [ "$SKIP_ORIGINAL_BYTES_SCAN" != 1 ]; then\n', "\nelse\n")),
        ):
            with self.subTest(writer):
                block, = (part for part in recipe.split("\n```") if f"python tools/stage_install.py {writer}" in part
                          or f"python3 tools/stage_install.py {writer}" in part)
                before, command = block.split(writer)
                places = [before.find(step) for step in steps]
                self.assertNotIn(-1, places)
                self.assertEqual(places, sorted(places))
                self.assertIn(given, command)

    def _main(self, *arguments: str) -> tuple[int, str]:
        output = io.StringIO()
        with mock.patch.object(stage_install.stage_runtime_dlls, "verify_runtime_manifest", _no_runtime_check), \
                contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            status = stage_install.main(list(arguments))
        return status, output.getvalue()

    def test_the_command_reports_pass_not_run_and_fail(self):
        head = stage_install.resolve_commit("HEAD")
        original = ("--original-bytes", str(self.disc), "--original-bytes", str(self.modules))
        leak = self.disc_bytes[70:134]
        for given, content, status, line in (
            (original, b"", 0, '"original_bytes_scan": "PASS"'),
            ((), b"", 0, '"original_bytes_scan": "NOT_RUN"'),
            (original, leak, 1, "FAIL: ORIGINAL_BYTES_FOUND"),
        ):
            with self.subTest(line):
                stage, pins = self._stage(content)
                (stage / "toolchain.json").write_text(json.dumps({"candidate": {"commit": head}}), encoding="utf-8")
                _reference_pins(stage, pins)
                out, record = pins.parent / "out.zip", pins.parent / "record.json"
                got, output = self._main(
                    "--portable-zip", str(out), "--zip-stage", str(stage), "--source-date-epoch", str(_EPOCH),
                    "--record", str(record), "--artifact-reference", str(pins), *given)
                self.assertEqual(got, status, output)
                self.assertIn(line, output)
                self.assertEqual((out.exists(), record.exists()), (status == 0, status == 0))
                if status == 0:
                    self.assertNotIn("original_bytes", record.read_text(encoding="utf-8"))
                self.assertNotIn(str(self.disc), output)
        for content, status, line in ((b"", 0, "original bytes scan: PASS (2 package files)"),
                                      (leak, 1, "FAIL: ORIGINAL_BYTES_FOUND")):
            with self.subTest(line, mode="--scan-package"):
                got, output = self._main("--scan-package", str(self._package(content)), *original)
                self.assertEqual(got, status, output)
                self.assertIn(line, output)
        for arguments in (("--scan-package", str(self.root)), ("--dest", str(self.root / "x"), *original),
                          ("--scan-package", str(self.root), "--dry-run", *original)):
            with self.subTest(arguments[0]), self.assertRaises(SystemExit):
                self._main(*arguments)


class PackedZipTests(unittest.TestCase):
    """The ZIP of a stage that carries the build tools holds them and the source tree packed (#4266)."""

    PAGES = {
        "README.md": "[setup](source/docs/SETUP.md) [site](https://example.org) [up](../elsewhere.md)\n",
        "docs/SETUP.md": "[tool](../source/tools/nk_cli.py)\n",
        "source/docs/SETUP.md": "[credits](../CREDITS.md#top) [gone](../missing.md)\n",
        "source/CREDITS.md": "[clay](third_party/clay/)\n",
        "source/tools/README.md": "[not linked](private.py)\n",
        "prereqs/notices/a/README.html": '<a href="../../python/python.exe">its own link</a>\n',
    }
    OUTSIDE = {"README.md", "docs/SETUP.md", "source/docs/SETUP.md", "source/CREDITS.md", "prereqs/notices/a/README.html",
               "source/tools/nk_cli.py", "source/third_party/clay/clay.h", "source/third_party/clay/LICENSE",
               "source/assets/enhancements/games/A.json", "source/assets/prereq_manifest.json", "prereqs/installed.json",
               "source/assets/music/LICENSE", "source/assets/upstream/pspdev.NOTICE.md", "source/tests/fonts/OFL.txt",
               "source/third_party/licenses/harfbuzz/ms-use-COPYING.txt", "source/third_party/licenses/uOFW.txt",
               "toolchain.json", "bin/nakagawa_player.exe", "bin/assets/music/m.ogg", "bin/runtime-manifest.json"}
    INSIDE = {"source.zip": {"source/Makefile", "source/src/rt/a.c", "source/third_party/clay/tests/t.c",
                             "source/tools/README.md", "source/tools/private.py", "source/tools/package_notices.py",
                             "source/tools/codegen.py", "source/tools/title_codegen_plan.py",
                             *(f"source/{name}" for name in package_cache.ANALYZER_SOURCES)},
              "prereqs/build-tools.zip": {"prereqs/bundle-inventory.txt", "prereqs/python/python.exe",
                                          "prereqs/msys64/ucrt64/bin/gcc.exe",
                                          "prereqs/msys64/ucrt64/share/licenses/gcc/COPYING"}}

    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.stage = self._stage("a")

    def _stage(self, name: str, *, mtime: float = 1_700_000_000) -> Path:
        stage = self.root / name / "stage"
        for path in sorted(self.OUTSIDE.union(*self.INSIDE.values()), reverse=name != "a"):
            target = stage / path
            target.parent.mkdir(parents=True, exist_ok=True)
            data = _STAGE_FILES["toolchain.json"] if path == "toolchain.json" else f"synthetic {path}\n".encode()
            target.write_bytes(self.PAGES[path].encode() if path in self.PAGES else data)
            os.utime(target, (mtime, mtime))
        return stage

    def _write(self, stage: Path, name: str = "out.zip", **kwargs) -> dict:
        summary: dict = stage_install.write_portable_zip(
            stage, self.root / name, source_date_epoch=_EPOCH, verify_runtime=_no_runtime_check,
            artifact_reference=_reference_pins(stage, self.root / f"{name}.json"), **kwargs)
        return summary

    def test_each_file_is_in_the_zip_once_and_what_a_reader_opens_is_outside(self):
        self._write(self.stage)
        with zipfile.ZipFile(self.root / "out.zip") as archive:
            self.assertEqual(set(archive.namelist()),
                             {*self.OUTSIDE, *self.INSIDE, "prereqs/unpack-list.txt", "SHA256SUMS.txt"})
            for info in archive.infolist():
                self.assertEqual(info.date_time, (2026, 10, 1, 0, 0, 0), info.filename)
                # The two archives are compressed already: stored, so nothing is unpacked twice to read them.
                self.assertEqual(info.compress_type,
                                 zipfile.ZIP_STORED if info.filename in self.INSIDE else zipfile.ZIP_DEFLATED, info.filename)
            for pack, names in self.INSIDE.items():
                with archive.open(pack) as stream, zipfile.ZipFile(stream) as inner:
                    self.assertEqual(inner.namelist(), sorted(names))
                    for info in inner.infolist():
                        self.assertEqual((info.date_time, info.compress_type, info.external_attr >> 16, info.extra),
                                         ((2026, 10, 1, 0, 0, 0), zipfile.ZIP_DEFLATED, 0o100644, b""), info.filename)
                        self.assertEqual(inner.read(info), (self.stage / info.filename).read_bytes())

    def test_no_link_of_a_page_outside_leads_nowhere(self):
        self._write(self.stage)
        unpacked = self.root / "unpacked"
        with zipfile.ZipFile(self.root / "out.zip") as archive:
            archive.extractall(unpacked)
        checked = 0
        for page in unpacked.rglob("*.md"):
            for target in stage_install.lint_docs.linked_files(page):
                if (self.stage / target.relative_to(unpacked.parent if target.parent == self.root else unpacked)).exists():
                    self.assertTrue(target.exists(), f"{page.name} links {target}")
                    checked += 1
        self.assertEqual(checked, 4)
        self.assertTrue((unpacked / "source/third_party/clay/clay.h").is_file())

    def test_the_list_names_every_file_of_the_two_whole_folders(self):
        self._write(self.stage)
        with zipfile.ZipFile(self.root / "out.zip") as archive:
            head, *rows = archive.read("prereqs/unpack-list.txt").decode("utf-8").splitlines()
        self.assertEqual(head, "nakagawa-unpack-list 1 " + " ".join(
            stage_install.source_build_identity(self.stage / "source")))
        listed = {row.split(" ", 2)[2]: tuple(row.split(" ", 2)[:2]) for row in rows}
        self.assertEqual(list(listed), sorted(listed, key=lambda name: name.encode("utf-8")))
        whole = {name: name for name in self.OUTSIDE.union(*self.INSIDE.values()) if name.startswith(("source/", "prereqs/"))}
        whole["source/assets/music/m.ogg"] = "bin/assets/music/m.ogg"  # --assets-once keeps it in bin/ alone
        self.assertEqual(listed, {name: (hashlib.sha256((self.stage / path).read_bytes()).hexdigest(),
                                         str((self.stage / path).stat().st_size)) for name, path in whole.items()})

    def test_the_stage_stays_whole_and_the_checksums_cover_what_the_zip_holds(self):
        before = {path.relative_to(self.stage).as_posix() for path in self.stage.rglob("*") if path.is_file()}
        summary = self._write(self.stage)
        after = {path.relative_to(self.stage).as_posix() for path in self.stage.rglob("*") if path.is_file()}
        # The installer is built from the stage and checks it against this list.
        self.assertEqual(after, before | {"SHA256SUMS.txt"})
        staged = (self.stage / "SHA256SUMS.txt").read_text(encoding="utf-8")
        self.assertEqual({line.split("  ", 1)[1] for line in staged.splitlines()}, before)
        with zipfile.ZipFile(self.root / "out.zip") as archive:
            sums = archive.read("SHA256SUMS.txt")
            self.assertEqual({line.split("  ", 1)[1]: line.split("  ", 1)[0] for line in sums.decode().splitlines()},
                             {name: hashlib.sha256(archive.read(name)).hexdigest() for name in archive.namelist()
                              if name != "SHA256SUMS.txt"})
            self.assertEqual(summary["files"], len(archive.namelist()))
            self.assertEqual(summary["unpacked_bytes"], sum(info.file_size for info in archive.infolist()))
        self.assertEqual(summary["sha256sums_sha256"], hashlib.sha256(sums).hexdigest())

    def test_two_builds_are_byte_identical(self):
        self._write(self.stage, "one.zip")
        self._write(self._stage("b", mtime=1_800_000_000), "two.zip")
        self.assertEqual((self.root / "one.zip").read_bytes(), (self.root / "two.zip").read_bytes())

    def test_game_bytes_inside_an_archive_are_found_by_their_file_name(self):
        disc = self.root / "disc.iso"
        disc.write_bytes(random.Random(4266).randbytes(9000))
        self._write(self.stage, original_bytes=[disc])
        leaking = self.stage / "source/src/rt/a.c"
        leaking.write_bytes(b"int a;" + disc.read_bytes()[1000:1064] + b"int b;")
        with self.assertRaisesRegex(stage_install.InstallError, "ORIGINAL_BYTES_FOUND.*\n(.*\n)?  'source/src/rt/a.c' at offset 6"):
            self._write(self.stage, "leak.zip", original_bytes=[disc])
        self.assertFalse((self.root / "leak.zip").exists())
        # The same through --scan-package on a folder the ZIP was unpacked to.
        self._write(self.stage, "leak.zip")
        with zipfile.ZipFile(self.root / "leak.zip") as archive:
            archive.extractall(self.root / "unpacked")
        with self.assertRaisesRegex(stage_install.InstallError, "'source/src/rt/a.c' at offset 6"):
            stage_install.scan_original_bytes(self.root / "unpacked", stage_install.original_input_files([disc]))
        # The archive of the build tools is opened too.
        (self.stage / "prereqs/python/python.exe").write_bytes(b"MZ" + disc.read_bytes()[2000:2064])
        with self.assertRaisesRegex(stage_install.InstallError, "'prereqs/python/python.exe' at offset 2"):
            self._write(self.stage, "tools.zip", original_bytes=[disc])
        self.assertFalse((self.root / "tools.zip").exists())

    def test_the_linux_archive_and_a_stage_without_the_tools_stay_as_they_were(self):
        names = {path.relative_to(self.stage).as_posix() for path in self.stage.rglob("*") if path.is_file()}
        out = self.root / _TAR_NAME
        stage_install.write_portable_tar(self.stage, out, source_date_epoch=_EPOCH, verify_runtime=_no_runtime_check,
                                         executable=lambda _path: False,
                                         artifact_reference=_reference_pins(self.stage, self.root / "tar.json"))
        with tarfile.open(out) as tar:
            root = _TAR_NAME.removesuffix(".tar.gz") + "/"
            self.assertEqual({info.name.removeprefix(root) for info in tar if info.isfile()}, names | {"SHA256SUMS.txt"})
        (self.stage / "prereqs/bundle-inventory.txt").unlink()
        self._write(self.stage, "plain.zip")
        with zipfile.ZipFile(self.root / "plain.zip") as archive:
            self.assertEqual(set(archive.namelist()), names - {"prereqs/bundle-inventory.txt"} | {"SHA256SUMS.txt"})


class PortableTarTests(unittest.TestCase):
    """--portable-tar: the Linux archive is the portable ZIP's byte-reproducible counterpart (#306)."""

    def setUp(self) -> None:
        self._temp = tempfile.TemporaryDirectory()
        self.root = Path(self._temp.name)

    def tearDown(self):
        self._temp.cleanup()

    def _tar(self, stage: Path, name: str = _TAR_NAME, *, folder: str = "out", **kwargs) -> Path:
        out = self.root / folder / name
        pins = kwargs.pop("artifact_reference", None) or _reference_pins(stage, self.root / f"{folder}-pins.json")
        stage_install.write_portable_tar(stage, out, source_date_epoch=kwargs.pop("epoch", _EPOCH),
                                         verify_runtime=kwargs.pop("verify", _no_runtime_check),
                                         executable=kwargs.pop("executable", _programs_by_name(stage)),
                                         artifact_reference=pins, **kwargs)
        return out

    def _refused(self, code: str, stage: Path, out: Path, **kwargs) -> None:
        kwargs.setdefault("verify_runtime", _no_runtime_check)
        kwargs.setdefault("executable", _programs_by_name(stage))
        with self.assertRaisesRegex(stage_install.InstallError, code):
            stage_install.write_portable_tar(stage, out, source_date_epoch=_EPOCH, **kwargs)
        self.assertFalse(out.exists() or out.with_name(out.name + ".part").exists())

    def test_two_builds_of_the_same_stage_are_byte_identical(self):
        first = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        second = _make_stage(self.root / "b", reverse=True, mtime=1_800_000_000)
        one = self._tar(first, folder="one")
        two = self._tar(second, folder="two")
        self.assertEqual(one.read_bytes(), two.read_bytes())

    def test_entries_sit_under_one_folder_sorted_dated_and_owned_by_nobody(self):
        stage = _make_stage(self.root / "a", reverse=True, mtime=1_700_000_000)
        out = self._tar(stage)
        data = out.read_bytes()
        # gzip: no FNAME or other optional field (FLG 0), MTIME 0.
        self.assertEqual(data[:4], b"\x1f\x8b\x08\x00")
        self.assertEqual(data[4:8], bytes(4))
        folders = {"/".join(name.split("/")[:count]) for name in [*_STAGE_FILES, *_STAGE_EMPTY]
                   for count in range(1, name.count("/") + 1)} | set(_STAGE_EMPTY)
        expected = [_TAR_ROOT + "/"] + [f"{_TAR_ROOT}/{name}/" for name in folders] + \
                   [f"{_TAR_ROOT}/{name}" for name in [*_STAGE_FILES, "SHA256SUMS.txt"]]
        expected.sort(key=lambda name: name.encode("utf-8"))
        with tarfile.open(out, "r:gz") as archive:
            self.assertEqual(archive.format, tarfile.PAX_FORMAT)
            infos = archive.getmembers()
            stored = [info.name + ("/" if info.isdir() else "") for info in infos]
            self.assertEqual(stored, expected)
            for info in infos:
                with self.subTest(member=info.name):
                    self.assertTrue(info.isdir() or info.isreg())
                    self.assertEqual((info.uid, info.gid, info.uname, info.gname), (0, 0, "", ""))
                    self.assertEqual(info.mtime, _EPOCH)
                    relative = info.name.removeprefix(_TAR_ROOT + "/")
                    program = info.isdir() or relative in _TAR_PROGRAMS
                    self.assertEqual(info.mode, 0o755 if program else 0o644)
            self.assertEqual(archive.extractfile(f"{_TAR_ROOT}/source/fixtures/café.txt").read(),
                             "café\n".encode())
            sums = archive.extractfile(f"{_TAR_ROOT}/SHA256SUMS.txt").read().decode("utf-8").splitlines()
        listed = [line.split("  ", 1)[1] for line in sums]
        self.assertEqual(listed, sorted(_STAGE_FILES, key=lambda name: name.encode("utf-8")))
        for line in sums:
            digest, name = line.split("  ", 1)
            self.assertEqual(digest, hashlib.sha256(_STAGE_FILES[name]).hexdigest())

    @unittest.skipIf(os.name == "nt", "Windows keeps no execute bit, so the stage's own modes cannot be set there")
    def test_extracted_modes_follow_the_stage_execute_bit(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        (stage / "bin" / "nakagawa_player").write_bytes(b"\x7fELF player")
        for path in stage.rglob("*"):
            if path.is_file():
                path.chmod(0o644)
        (stage / "bin" / "nakagawa_player").chmod(0o750)
        (stage / "docs" / "SETUP.md").chmod(0o604)
        out = self._tar(stage, executable=None)
        unpacked = self.root / "unpacked"
        with tarfile.open(out, "r:gz") as archive:
            archive.extractall(unpacked, filter="data")
        top = unpacked / _TAR_ROOT
        self.assertEqual([child.name for child in unpacked.iterdir()], [_TAR_ROOT])
        self.assertEqual((top / "bin" / "nakagawa_player").stat().st_mode & 0o777, 0o755)
        self.assertEqual((top / "docs" / "SETUP.md").stat().st_mode & 0o777, 0o644)
        self.assertEqual((top / "bin" / "SDL3.dll").stat().st_mode & 0o777, 0o644)

    def test_an_output_name_that_links_to_another_name_is_refused(self):
        """Failing-before: the folder took the link's name and the file its target's (#306)."""
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        out = self.root / "out"
        out.mkdir()
        target = out / _TAR_NAME
        alias = out / "alias.tar.gz"
        try:
            alias.symlink_to(target.name)
        except (OSError, NotImplementedError) as exc:
            self.skipTest(f"this host makes no symbolic links: {exc}")
        self._refused("PORTABLE_TAR_ALIAS", stage, alias,
                      artifact_reference=_reference_pins(stage, self.root / "pins.json"))
        self.assertFalse(target.exists() or target.with_name(target.name + ".part").exists())
        # A linked folder leaves the file its own name, so the archive is written through it.
        (self.root / "real").mkdir()
        (self.root / "linked").symlink_to(self.root / "real", target_is_directory=True)
        written = self._tar(stage, folder="linked")
        self.assertTrue((self.root / "real" / _TAR_NAME).is_file())
        with tarfile.open(written, "r:gz") as archive:
            self.assertEqual(archive.getmembers()[0].name, _TAR_ROOT)

    def test_a_host_without_execute_bits_is_refused_before_anything_is_written(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        out = self.root / _TAR_NAME
        stale = (stage / "SHA256SUMS.txt").read_bytes()
        with mock.patch.object(stage_install, "IS_WINDOWS", True):
            self._refused("PORTABLE_TAR_MODE_UNKNOWN", stage, out, executable=None,
                          artifact_reference=_reference_pins(stage, self.root / "pins.json"))
        self.assertEqual((stage / "SHA256SUMS.txt").read_bytes(), stale)

    def test_an_output_name_without_tar_gz_is_refused(self):
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        pins = _reference_pins(stage, self.root / "pins.json")
        for name in ("out.tgz", "out.zip", "out.tar", ".tar.gz"):
            with self.subTest(name=name):
                self._refused("PORTABLE_TAR_NAME", stage, self.root / name, artifact_reference=pins)

    def test_every_portable_zip_refusal_has_its_tar_counterpart(self):
        out = self.root / _TAR_NAME
        stage = _make_stage(self.root / "a", reverse=False, mtime=1_700_000_000)
        pins = _reference_pins(stage, self.root / "pins.json")
        out.write_bytes(b"keep")
        self._refused_existing(stage, out, pins)
        self._refused("PORTABLE_TAR_INSIDE_STAGE", stage, stage / _TAR_NAME, artifact_reference=pins)
        self._refused("PORTABLE_STAGE_MISSING", self.root / "no-stage", out, artifact_reference=pins)
        self._refused("PORTABLE_ARTIFACT_REFERENCE_REQUIRED", stage, out)
        self._refused("PORTABLE_SOURCE_COMMIT_MISMATCH", stage, out, artifact_reference=pins,
                      expected_commit="1" * 40)
        with mock.patch.object(stage_install.stage_runtime_dlls, "verify_runtime_manifest",
                               side_effect=stage_runtime_dlls.StageError("RUNTIME_MANIFEST_MISSING: x")):
            self._refused("PORTABLE_RUNTIME_UNVERIFIED: RUNTIME_MANIFEST_MISSING", stage, out,
                          artifact_reference=pins, verify_runtime=None)
        other = _make_stage(self.root / "other", reverse=False, mtime=1_700_000_000)
        (other / "toolchain.json").write_text(json.dumps({"candidate": {"commit": "ab" * 20}}), encoding="utf-8")
        self._refused("PORTABLE_ARTIFACT_REFERENCE_COMMIT", stage, out,
                      artifact_reference=_reference_pins(other, self.root / "other-pins.json"))
        self._refused("PORTABLE_ARTIFACT_UNVERIFIED: ARTIFACT_REFERENCE_NOT_SEPARATE", stage, out,
                      artifact_reference=stage)
        (stage / "toolchain.json").unlink()
        self._refused("PORTABLE_SOURCE_COMMIT_MISSING", stage, out, artifact_reference=pins)

    def _refused_existing(self, stage: Path, out: Path, pins: Path) -> None:
        with self.assertRaisesRegex(stage_install.InstallError, "PORTABLE_TAR_EXISTS"):
            stage_install.write_portable_tar(stage, out, source_date_epoch=_EPOCH, verify_runtime=_no_runtime_check,
                                             executable=_programs_by_name(stage), artifact_reference=pins)
        self.assertEqual(out.read_bytes(), b"keep")
        out.unlink()

    def test_links_special_names_and_git_metadata_in_the_stage_are_refused(self):
        stage = _make_stage(self.root / "g", reverse=False, mtime=1_700_000_000)
        pins = _reference_pins(stage, self.root / "pins.json")
        (stage / "source" / ".git").mkdir()
        (stage / "source" / ".git" / "HEAD").write_text("ref: refs/heads/master\n", encoding="utf-8")
        self._refused("PORTABLE_STAGE_GIT_METADATA", stage, self.root / _TAR_NAME, artifact_reference=pins)
        shutil.rmtree(stage / "source" / ".git")
        try:
            os.symlink(stage / "docs" / "SETUP.md", stage / "docs" / "link.md")
        except (OSError, NotImplementedError) as exc:
            self.skipTest(f"this host cannot create a symbolic link: {exc}")
        self._refused("PORTABLE_STAGE_LINK", stage, self.root / _TAR_NAME, artifact_reference=pins)

    def test_a_closed_archive_with_an_unlisted_member_is_not_promoted(self):
        reference = _make_stage(self.root / "reference", reverse=True, mtime=1_800_000_000)
        pins = _reference_pins(reference, self.root / "pins.json")
        stage = self.root / "stage"
        shutil.copytree(reference, stage)
        (stage / "docs" / "unlisted.txt").write_bytes(b"extra")
        self._refused("PORTABLE_ARTIFACT_UNVERIFIED: ARTIFACT_MEMBER_UNEXPECTED: docs/unlisted.txt",
                      stage, self.root / _TAR_NAME, artifact_reference=pins)
        (stage / "docs" / "unlisted.txt").unlink()
        (stage / "docs" / "SETUP.md").write_bytes(b"# Setup?")
        # The checksum list, derived from the pins, is the first member that differs.
        self._refused("PORTABLE_ARTIFACT_UNVERIFIED: ARTIFACT_MEMBER_DIGEST: SHA256SUMS.txt",
                      stage, self.root / _TAR_NAME, artifact_reference=pins)

    def _cli(self, stage: Path, out: Path, *options: str, record: Path | None = None,
             revision: str = "HEAD", stage_flag: str = "--archive-stage") -> tuple[int, str, str]:
        stdout, stderr = io.StringIO(), io.StringIO()
        with mock.patch.object(stage_install.stage_runtime_dlls, "verify_runtime_manifest", _no_runtime_check), \
                mock.patch.object(stage_install, "_execute_bit_reader", lambda: _programs_by_name(stage)), \
                contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            status = stage_install.main(["--portable-tar", str(out), stage_flag, str(stage),
                                         "--source-date-epoch", str(_EPOCH), "--revision", revision,
                                         *(() if record is None else ("--record", str(record))),
                                         *(options or ("--artifact-reference",
                                                       str(_reference_pins(stage, out.parent / "pins.json"))))])
        return status, stdout.getvalue(), stderr.getvalue()

    def _head_stage(self, side: str, *, reverse: bool = False, mtime: float = 1_700_000_000) -> Path:
        stage = _make_stage(self.root / side, reverse=reverse, mtime=mtime)
        head = stage_install.resolve_commit("HEAD")
        (stage / "toolchain.json").write_text(json.dumps({"candidate": {"commit": head}}), encoding="utf-8")
        return stage

    def test_a_release_dry_run_gives_two_identical_records(self):
        records = []
        for side, reverse, mtime, flag in (("a", False, 1_700_000_000, "--archive-stage"),
                                           ("b", True, 1_800_000_000, "--zip-stage")):
            stage = self._head_stage(side, reverse=reverse, mtime=mtime)
            out = self.root / f"{side}-out" / _TAR_NAME
            out.parent.mkdir()
            record = self.root / f"{side}-out" / "record.json"
            status, stdout, stderr = self._cli(stage, out, record=record, stage_flag=flag)
            self.assertEqual(status, 0, stderr)
            report = json.loads(stdout)
            self.assertEqual(report["event"], "portable-tar")
            self.assertEqual(report["sha256"], hashlib.sha256(out.read_bytes()).hexdigest())
            records.append((record.read_bytes(), out))
        self.assertEqual(records[0][0], records[1][0])
        self.assertEqual(records[0][1].read_bytes(), records[1][1].read_bytes())
        record = json.loads(records[0][0])
        self.assertEqual(record["format"], "nakagawa-portable-tar-record")
        self.assertEqual(record["tar_name"], _TAR_NAME)
        self.assertEqual(record["root_folder"], _TAR_ROOT)
        self.assertEqual(record["tar_bytes"], records[0][1].stat().st_size)
        self.assertEqual(record["source_commit"], stage_install.resolve_commit("HEAD"))
        self.assertEqual(record["source_date_epoch"], _EPOCH)
        self.assertEqual(record["executable_files"], len(_TAR_PROGRAMS))
        self.assertEqual(record["files"], len(_STAGE_FILES) + 1)
        self.assertEqual(record["empty_folders"], len(_STAGE_EMPTY))
        self.assertIn("zlib", record)
        self.assertNotIn("tar", record)
        self.assertNotIn(str(self.root).replace("\\", "\\\\"), records[0][0].decode("ascii"))
        # The produced name passes the release asset contract beside the Windows ZIP.
        self.assertEqual(stage_install.check_release_assets(
            _GOOD_ASSETS + [records[0][1].name, f"{records[0][1].name}.sha256"]), [])

    def test_the_cli_refuses_what_the_zip_cli_refuses(self):
        stage = self._head_stage("a")
        out = self.root / _TAR_NAME
        pins = _reference_pins(stage, self.root / "pins.json")
        reference = ("--artifact-reference", str(pins))
        cases = [
            (out, out, "HEAD", "PORTABLE_RECORD_IS_TAR"),
            (out, out / "record.json", "HEAD", "PORTABLE_RECORD_IS_TAR"),
            (out, stage / "record.json", "HEAD", "PORTABLE_RECORD_INSIDE_STAGE"),
            (out, pins, "HEAD", "PORTABLE_RECORD_OVERLAPS_REFERENCE"),
            (out, self.root / "record.json", "no-such-revision-306", "PORTABLE_REVISION_UNRESOLVED"),
            (self.root / "out.tgz", self.root / "record.json", "HEAD", "PORTABLE_TAR_NAME"),
        ]
        for tar_path, record, revision, code in cases:
            with self.subTest(code=code, record=str(record)):
                status, _, stderr = self._cli(stage, tar_path, *reference, record=record, revision=revision)
                self.assertEqual(status, 1)
                self.assertIn(code, stderr)
                self.assertFalse(tar_path.exists() or (self.root / "record.json").exists())
        (self.root / "record.json").write_bytes(b"keep")
        status, _, stderr = self._cli(stage, out, *reference, record=self.root / "record.json")
        self.assertEqual(status, 1)
        self.assertIn("PORTABLE_RECORD_EXISTS", stderr)
        self.assertEqual((self.root / "record.json").read_bytes(), b"keep")
        self.assertFalse(out.exists())
        for argv in (["--portable-tar", str(out)],
                     ["--portable-tar", str(out), "--portable-zip", str(self.root / "x.zip"),
                      "--archive-stage", str(stage)]):
            with self.subTest(argv=argv), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                stage_install.main(argv)


_V = "0.0.2"
_PLAYER = f"nakagawa-recomp-{_V}-windows-x64.zip"
_SOURCES = f"nakagawa-recomp-{_V}-prerequisite-sources.zip"
_GOOD_ASSETS = [_PLAYER, f"{_PLAYER}.sha256", f"{_PLAYER}.sha256.minisig", _SOURCES, f"{_SOURCES}.sha256"]
_SETUP = f"nakagawa-recomp-{_V}-windows-x64-setup.exe"
_SETUP_ASSETS = [_SETUP, f"{_SETUP}.sha256"]


def _windows_spelling(path) -> str:
    """A path as Windows writes it, so one path compares equal however its separators were made."""
    return str(path).replace("/", "\\") if os.name == "nt" else str(path)


class UninstallTests(unittest.TestCase):
    """--uninstall removes what the install wrote and never the user's data (#2003, #324)."""

    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.addCleanup(self._temp.cleanup)
        self.root = Path(self._temp.name)
        self.repo = _fixture_repo(self.root)
        self.player = self.root / "nakagawa_player.exe"
        self.player.write_bytes(b"player")
        self.dest = self.root / "Nakagawa Recomp"
        stage_install.stage_install(self.dest, self.player, repo=self.repo,
                                    stage_dlls=_fake_stager)
        # The per-user folders sit beside the install, as %LOCALAPPDATA%\Nakagawa does.
        self.user = self.root / "LocalAppData" / "Nakagawa"
        for leaf, name in (("data", "library.json"), ("saves", "UCUS00000.sav"),
                           ("config", "settings.json"), ("logs", "game.txt")):
            (self.user / leaf).mkdir(parents=True)
            (self.user / leaf / name).write_text(leaf, encoding="utf-8")
        self.shortcuts = self.root / "Programs"
        self.shortcuts.mkdir()
        self.lnk = self.shortcuts / stage_install.SHORTCUT_NAME
        # Only Windows writes and reads a real .lnk; here each one holds the path of what it starts.
        self.lnk.write_text(str(self.dest / "bin" / "nakagawa_player.exe"), encoding="utf-8")
        for patcher in (
            mock.patch.object(stage_install, "IS_WINDOWS", True),
            mock.patch.object(stage_install, "read_shortcut_target",
                              side_effect=lambda shortcut: shortcut.read_text(encoding="utf-8")),
        ):
            patcher.start()
            self.addCleanup(patcher.stop)
        stage_install.record_integration(self.dest, [self.lnk])

    def _user_files(self):
        return sorted(str(path.relative_to(self.user)) for path in self.user.rglob("*")
                      if path.is_file())

    def test_removes_the_install_its_marker_and_its_shortcuts(self):
        summary = stage_install.uninstall(self.dest)
        self.assertFalse(self.dest.exists(), "an emptied install folder goes too")
        self.assertFalse(self.lnk.exists())
        self.assertEqual(summary["removed_integration"], [str(self.lnk)])
        self.assertEqual(summary["left_in_folder"], [])

    def test_a_shortcut_that_starts_another_copy_or_cannot_be_read_stays(self):
        """#5962: another copy installed later writes the same shortcut name."""
        for name, target in (("another copy", str(self.root / "B" / "bin" / "nakagawa_player.exe")),
                             ("unreadable", "")):
            with self.subTest(target=name):
                self.lnk.write_text(target, encoding="utf-8")
                summary = stage_install.uninstall(self.dest, dry_run=True)
                self.assertEqual(summary["removed_integration"], [])
                self.assertEqual(summary["skipped_integration"], [str(self.lnk)])
        stage_install.uninstall(self.dest)
        self.assertFalse(self.dest.exists())
        self.assertTrue(self.lnk.is_file())

    def test_a_v0_0_4_shortcut_of_a_renamed_player_is_removed(self):
        """v0.0.4 wrote nakagawa_player.exe as the target even when the player had another name."""
        self._rewrite_marker(lambda record: record.update(player="bin/example.exe"))
        (self.dest / "bin" / "nakagawa_player.exe").rename(self.dest / "bin" / "example.exe")
        self.assertEqual(stage_install.uninstall(self.dest)["removed_integration"], [str(self.lnk)])
        self.assertFalse(self.lnk.exists())

    def test_never_touches_the_per_user_folders(self):
        before = self._user_files()
        self.assertEqual(len(before), 4)
        stage_install.uninstall(self.dest)
        self.assertEqual(self._user_files(), before)

    def test_a_file_the_user_added_beside_the_install_survives(self):
        (self.dest / "notes.txt").write_text("mine", encoding="utf-8")
        summary = stage_install.uninstall(self.dest)
        self.assertEqual((self.dest / "notes.txt").read_text(encoding="utf-8"), "mine")
        self.assertFalse((self.dest / "bin").exists())
        self.assertFalse((self.dest / stage_install.MARKER).exists())
        self.assertEqual(summary["left_in_folder"], ["notes.txt"])

    def test_dry_run_lists_and_removes_nothing(self):
        summary = stage_install.uninstall(self.dest, dry_run=True)
        self.assertTrue(summary["dry_run"])
        self.assertIn(str((self.dest / "bin").resolve()), summary["removed"])
        self.assertIn(str((self.dest / "source").resolve()), summary["removed"])
        self.assertTrue((self.dest / "bin" / "SDL3.dll").is_file())
        self.assertTrue(self.lnk.is_file())
        self.assertTrue((self.dest / stage_install.MARKER).is_file())

    def test_a_folder_without_the_marker_is_refused_untouched(self):
        other = self.root / "someone-elses"
        (other / "bin").mkdir(parents=True)
        (other / "bin" / "keep.dll").write_bytes(b"keep")
        with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_DESTINATION_NOT_OWNED"):
            stage_install.uninstall(other)
        self.assertTrue((other / "bin" / "keep.dll").is_file())

    def test_an_edited_marker_cannot_delete_another_file(self):
        precious = self.root / "Documents" / "thesis.docx"
        precious.parent.mkdir()
        precious.write_bytes(b"thesis")
        folder = self.root / "somefolder"
        folder.mkdir()
        marker = self.dest / stage_install.MARKER
        record = json.loads(marker.read_text(encoding="utf-8"))
        record["integration"] += [str(precious), str(folder), "relative/Nakagawa Recomp.lnk"]
        marker.write_text(json.dumps(record), encoding="utf-8")
        summary = stage_install.uninstall(self.dest)
        self.assertTrue(precious.is_file())
        self.assertTrue(folder.is_dir())
        self.assertEqual(summary["skipped_integration"],
                         [str(precious), str(folder), "relative/Nakagawa Recomp.lnk"])
        self.assertFalse(self.lnk.exists(), "the entry this tool wrote still goes")

    def test_a_shortcut_already_deleted_by_hand_is_not_an_error(self):
        self.lnk.unlink()
        summary = stage_install.uninstall(self.dest)
        self.assertEqual(summary["removed_integration"], [])
        self.assertFalse(self.dest.exists())

    def test_half_finished_staging_and_old_copies_go(self):
        (self.dest / ".staging-1234").mkdir()
        (self.dest / ".staging-1234" / "x").write_bytes(b"x")
        (self.dest / "bin.old").mkdir()
        stage_install.uninstall(self.dest)
        self.assertFalse(self.dest.exists())

    def test_portable_data_and_markers_stay(self):
        (self.dest / "bin" / "portable.txt").write_text("", encoding="utf-8")
        (self.dest / "bin" / "data" / "saves").mkdir(parents=True)
        save = self.dest / "bin" / "data" / "saves" / "UCUS00000.sav"
        save.write_bytes(b"save")
        summary = stage_install.uninstall(self.dest)
        self.assertEqual(save.read_bytes(), b"save")
        self.assertTrue((self.dest / "bin" / "portable.txt").is_file())
        self.assertFalse((self.dest / "bin" / "SDL3.dll").exists())
        self.assertFalse((self.dest / "bin" / "nakagawa_player.exe").exists())
        self.assertFalse((self.dest / "source").exists())
        self.assertTrue((self.dest / stage_install.MARKER).is_file())
        self.assertEqual(sorted(Path(kept).name for kept in summary["kept"]),
                         ["data", "portable.txt"])

    def test_portable_data_stays_when_the_marker_was_set_aside(self):
        """#5576: docs/SETUP.md says to set portable.txt aside to leave portable mode. The uninstall
        then took bin/ whole, with the saves in it."""
        save = self.dest / "bin" / "data" / "saves" / "UCUS00000.sav"
        save.parent.mkdir(parents=True)
        save.write_bytes(b"save")
        planned = stage_install.uninstall(self.dest, dry_run=True)
        self.assertEqual([Path(kept).name for kept in planned["kept"]], ["data"])
        summary = stage_install.uninstall(self.dest)
        self.assertEqual(save.read_bytes(), b"save")
        self.assertEqual([Path(kept).name for kept in summary["kept"]], ["data"])
        self.assertFalse((self.dest / "bin" / "nakagawa_player.exe").exists())
        self.assertTrue((self.dest / stage_install.MARKER).is_file())

    def test_portable_keep_names_follow_host_case_rules(self):
        current = self.dest / "bin"
        old = self.dest / "bin.old"
        old.mkdir()
        # On POSIX, use an exact marker to enter the portable branch and exercise
        # the data name comparison there and in the leftover directory.
        marker_name = "PORTABLE.TXT" if os.name == "nt" else "portable.txt"
        for folder in (current, old):
            (folder / "Data").mkdir()
            (folder / "Data" / "save.sav").write_bytes(b"save")
            (folder / marker_name).write_bytes(b"marker")
            (folder / "installed.dll").write_bytes(b"program")

        summary = stage_install.uninstall(self.dest)

        # The kept paths come back in the host's spelling; a Python whose separator is "/" (MSYS2's)
        # joins them with "\\" after a "/" root, so compare the same spelling on both sides (#3979).
        kept = [_windows_spelling(path) for path in summary["kept"]]
        self.assertTrue((self.dest / stage_install.MARKER).is_file())
        for folder in (current, old):
            with self.subTest(bin=folder.name):
                self.assertFalse((folder / "installed.dll").exists())
                marker = folder / marker_name
                data = folder / "Data"
                self.assertIn(_windows_spelling(marker.resolve()), kept)
                self.assertEqual(marker.read_bytes(), b"marker")
                if os.name == "nt":
                    self.assertIn(_windows_spelling(data.resolve()), kept)
                    self.assertEqual((data / "save.sav").read_bytes(), b"save")
                else:
                    self.assertFalse(data.exists())

    def test_a_second_uninstall_of_a_finished_one_is_refused(self):
        stage_install.uninstall(self.dest)
        with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_DESTINATION_NOT_OWNED"):
            stage_install.uninstall(self.dest)

    def test_a_link_inside_the_install_is_unlinked_not_followed(self):
        outside = self.root / "outside"
        outside.mkdir()
        (outside / "keep.txt").write_text("keep", encoding="utf-8")
        try:
            os.symlink(outside, self.dest / "source" / "escape", target_is_directory=True)
        except (OSError, NotImplementedError):
            self.skipTest("this host cannot create symbolic links")
        stage_install.uninstall(self.dest)
        self.assertEqual((outside / "keep.txt").read_text(encoding="utf-8"), "keep")

    @unittest.skipUnless(os.name == "nt", "directory junctions are a Windows feature")
    def test_a_junction_inside_the_install_is_removed_not_followed(self):
        # A junction needs no privilege on Windows, so this runs where the symlink test is skipped.
        outside = self.root / "junction-target"
        outside.mkdir()
        (outside / "keep.txt").write_text("keep", encoding="utf-8")
        junction = self.dest / "source" / "escape"
        made = subprocess.run(["cmd", "/c", "mklink", "/J", _windows_path(junction), _windows_path(outside)],
                              capture_output=True, text=True, check=False)
        self.assertEqual(made.returncode, 0, made.stdout + made.stderr)
        stage_install.uninstall(self.dest)
        self.assertEqual((outside / "keep.txt").read_text(encoding="utf-8"), "keep")
        self.assertFalse(junction.exists())

    @unittest.skipUnless(os.name == "nt", "directory junctions are a Windows feature")
    def test_a_bin_old_junction_is_removed_not_searched(self):
        """A junction is not is_symlink() on Windows; one named bin.old must not make another folder's
        files look like a leftover bin/ whose non-portable entries are deleted."""
        outside = self.root / "elsewhere"
        (outside / "data").mkdir(parents=True)
        (outside / "data" / "keep.sav").write_bytes(b"save")
        (outside / "keep.txt").write_text("keep", encoding="utf-8")
        junction = self.dest / "bin.old"
        made = subprocess.run(["cmd", "/c", "mklink", "/J", _windows_path(junction), _windows_path(outside)],
                              capture_output=True, text=True, check=False)
        self.assertEqual(made.returncode, 0, made.stdout + made.stderr)
        stage_install.uninstall(self.dest)
        self.assertEqual((outside / "keep.txt").read_text(encoding="utf-8"), "keep")
        self.assertEqual((outside / "data" / "keep.sav").read_bytes(), b"save")
        self.assertFalse(junction.exists() or junction.is_junction())

    def _record_custom_shortcut(self, name="Nak.lnk"):
        custom = self.shortcuts / name
        custom.write_bytes(b"lnk")
        stage_install.record_integration(self.dest, [custom])
        return custom

    def test_a_custom_named_shortcut_that_starts_this_install_is_removed(self):
        """A shortcut written with --shortcut <own name> is recorded, so uninstall removes it too."""
        custom = self._record_custom_shortcut()
        player = str(self.dest / "bin" / "nakagawa_player.exe")
        with mock.patch.object(stage_install, "IS_WINDOWS", True), \
                mock.patch.object(stage_install, "read_shortcut_target", return_value=player):
            summary = stage_install.uninstall(self.dest)
        self.assertFalse(custom.exists())
        self.assertIn(str(custom), summary["removed_integration"])
        self.assertEqual(summary["skipped_integration"], [])

    def test_a_custom_named_path_that_is_not_this_install_shortcut_is_kept(self):
        other = str(self.root / "other" / "bin" / "nakagawa_player.exe")
        custom = self._record_custom_shortcut()
        notes = self._record_custom_shortcut("notes.txt")
        with mock.patch.object(stage_install, "IS_WINDOWS", True), \
                mock.patch.object(stage_install, "read_shortcut_target", return_value=other) as reader:
            summary = stage_install.uninstall(self.dest)
        self.assertTrue(custom.is_file())
        self.assertTrue(notes.is_file())
        self.assertCountEqual(summary["skipped_integration"], [str(self.lnk), str(custom), str(notes)])
        # Never asked what a file that is no .lnk starts.
        self.assertEqual([call.args[0] for call in reader.call_args_list], [self.lnk, custom])

    def _rewrite_marker(self, change):
        marker = self.dest / stage_install.MARKER
        record = json.loads(marker.read_text(encoding="utf-8"))
        change(record)
        marker.write_text(json.dumps(record), encoding="utf-8")

    def _refused_untouched(self, dest):
        before = sorted(str(path) for path in dest.rglob("*"))
        with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_MARKER_INVALID"):
            stage_install.uninstall(dest)
        self.assertEqual(sorted(str(path) for path in dest.rglob("*")), before)
        self.assertTrue(self.lnk.is_file())

    def _write_plain_marker(self):
        """Replace the marker with a minimal valid one, for a test to make one change to."""
        (self.dest / stage_install.MARKER).unlink()
        stage_install._write_marker(self.dest, {
            "schema_version": stage_install.SCHEMA_VERSION, "source_commit": "x",
            "platform": "windows", "player": "bin/nakagawa_player.exe",
            "runtime_files": [], "integration": [str(self.lnk)]})

    def test_an_install_with_runtime_files_in_folders_is_uninstalled(self):
        """The real stager copies the fonts, the music and the Redump list into folders under bin/ and the
        marker records each by its path there (assets/redump/redump-psp.zip). The marker check allowed only
        plain file names, so --uninstall refused every install the tool had staged on Windows."""
        dest = self.root / "with folders"
        record = stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_nested_stager)
        marker = json.loads((dest / stage_install.MARKER).read_text(encoding="utf-8"))
        self.assertEqual(marker["runtime_files"], record["runtime_files"])
        self.assertIn("SDL3.dll", marker["runtime_files"])
        self.assertIn("assets/redump/redump-psp.zip", marker["runtime_files"])
        self.assertTrue(any(name.startswith("assets/fonts/ui/") and name.count("/") > 3
                            for name in marker["runtime_files"]), marker["runtime_files"])
        for name in marker["runtime_files"]:
            self.assertTrue((dest / "bin" / name).is_file(), name)
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = stage_install.main(["--uninstall", "--dry-run", "--dest", str(dest)])
        self.assertEqual(code, 0, err.getvalue())
        self.assertIn(str((dest / "bin").resolve()), json.loads(out.getvalue())["removed"])
        self.assertTrue((dest / "bin" / "assets" / "redump" / "redump-psp.zip").is_file())
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = stage_install.main(["--uninstall", "--dest", str(dest)])
        self.assertEqual(code, 0, err.getvalue())
        self.assertEqual(json.loads(out.getvalue())["left_in_folder"], [])
        self.assertFalse(dest.exists())

    def test_a_runtime_file_in_a_folder_under_bin_is_not_a_refusal(self):
        self._write_plain_marker()
        self._rewrite_marker(lambda r: r.update(
            runtime_files=["SDL3.dll", "sub/evil.dll", "assets/fonts/ui/geist/Geist-Regular.ttf"]))
        stage_install.uninstall(self.dest)
        self.assertFalse(self.dest.exists())

    def test_an_unsafe_runtime_file_is_refused_untouched(self):
        for name, unsafe in (
            ("absolute", "/abs/evil.dll"),
            ("network share", "//server/share/evil.dll"),
            ("drive", "C:/evil.dll"),
            ("drive-relative", "C:evil.dll"),
            ("colon", "assets/evil.dll:stream"),
            ("backslash", "assets\\evil.dll"),
            ("backslash parent", "..\\..\\evil.dll"),
            ("NUL", "assets/evil\0.dll"),
            ("empty", ""),
            ("dot", "."),
            ("dot dot", ".."),
            ("parent first", "../evil.dll"),
            ("parent inside", "assets/../../evil.dll"),
            ("parent last", "assets/.."),
            ("dot segment", "assets/./evil.dll"),
            ("empty segment", "assets//evil.dll"),
            ("trailing slash", "assets/"),
            ("number", 5),
            ("null", None),
            ("boolean", True),
            ("list", ["SDL3.dll"]),
            ("object", {"path": "SDL3.dll"}),
        ):
            with self.subTest(name):
                self._write_plain_marker()
                # A safe name before and after it: one unsafe entry anywhere refuses the marker.
                self._rewrite_marker(lambda r, unsafe=unsafe: r.update(
                    runtime_files=["SDL3.dll", unsafe, "assets/redump/redump-psp.zip"]))
                self._refused_untouched(self.dest)
        for name, not_a_list in (("string", "SDL3.dll"), ("object", {"SDL3.dll": 1}), ("null", None)):
            with self.subTest(f"runtime_files is a {name}"):
                self._write_plain_marker()
                self._rewrite_marker(lambda r, value=not_a_list: r.update(runtime_files=value))
                self._refused_untouched(self.dest)

    def test_a_runtime_file_reached_through_a_link_out_of_the_install_is_refused(self):
        """Every segment is a plain name, but bin/assets is a link to a folder outside the install."""
        outside = self.root / "outside"
        outside.mkdir()
        (outside / "keep.dll").write_bytes(b"keep")
        link = self.dest / "bin" / "assets"
        if os.name == "nt":  # a junction needs no privilege
            made = subprocess.run(["cmd", "/c", "mklink", "/J", _windows_path(link), _windows_path(outside)],
                                  capture_output=True, text=True, check=False)
            self.assertEqual(made.returncode, 0, made.stdout + made.stderr)
        else:
            os.symlink(outside, link, target_is_directory=True)
        self._write_plain_marker()
        self._rewrite_marker(lambda r: r.update(runtime_files=["SDL3.dll", "assets/keep.dll"]))
        with self.assertRaisesRegex(stage_install.InstallError, "INSTALL_MARKER_INVALID.*resolves outside"):
            stage_install.uninstall(self.dest)
        self.assertEqual((outside / "keep.dll").read_bytes(), b"keep")
        self.assertTrue((self.dest / "bin" / "SDL3.dll").is_file())
        self.assertTrue(self.lnk.is_file())

    def test_a_marker_that_is_not_json_is_refused_untouched(self):
        (self.dest / stage_install.MARKER).write_text("not json {", encoding="utf-8")
        self._refused_untouched(self.dest)

    def test_a_marker_that_is_not_an_object_is_refused_untouched(self):
        (self.dest / stage_install.MARKER).write_text("[]", encoding="utf-8")
        self._refused_untouched(self.dest)

    def test_a_marker_without_the_keys_the_installer_writes_is_refused_untouched(self):
        (self.dest / stage_install.MARKER).write_text("{}", encoding="utf-8")
        self._refused_untouched(self.dest)

    def test_a_marker_listing_a_path_outside_the_install_is_refused_untouched(self):
        for change in (
            lambda r: r.update(player="bin/../../elsewhere.exe"),
            lambda r: r.update(player="/abs/nakagawa_player.exe"),
            lambda r: r.update(runtime_files=["..\\..\\evil.dll"]),
            lambda r: r.update(schema_version="2"),
            lambda r: r.update(schema_version=stage_install.SCHEMA_VERSION + 1),
            lambda r: r.update(integration="not-a-list"),
        ):
            with self.subTest(change=change):
                self._write_plain_marker()
                self._rewrite_marker(change)
                self._refused_untouched(self.dest)

    def test_a_drive_root_or_the_home_folder_is_refused(self):
        root = Path(self.root.anchor)
        for folder in (root, Path.home(), Path.home().parent):
            with self.subTest(folder=str(folder)), \
                    self.assertRaisesRegex(stage_install.InstallError, "UNINSTALL_DESTINATION_REFUSED"):
                stage_install.plan_uninstall(folder)

    def test_portable_data_in_a_leftover_old_bin_stays(self):
        old = self.dest / "bin.old"
        (old / "data" / "saves").mkdir(parents=True)
        (old / "data" / "saves" / "UCUS00000.sav").write_bytes(b"save")
        (old / "portable.txt").write_text("", encoding="utf-8")
        (old / "SDL3.dll").write_bytes(b"old")
        summary = stage_install.uninstall(self.dest)
        self.assertEqual((old / "data" / "saves" / "UCUS00000.sav").read_bytes(), b"save")
        self.assertTrue((old / "portable.txt").is_file())
        self.assertFalse((old / "SDL3.dll").exists())
        self.assertTrue((self.dest / stage_install.MARKER).is_file())
        self.assertEqual(sorted(Path(kept).name for kept in summary["kept"]),
                         ["data", "portable.txt"])

    def test_the_install_goes_before_its_shortcuts(self):
        order = []
        real = stage_install._remove_path

        def spy(path):
            order.append(Path(path))
            real(path)

        with mock.patch.object(stage_install, "_remove_path", spy):
            stage_install.uninstall(self.dest)
        self.assertEqual(order[-1], self.lnk)
        self.assertEqual(order[0], self.dest.resolve() / "bin")

    def test_the_command_line_reports_json_and_flags_misuse(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = stage_install.main(["--uninstall", "--dest", str(self.dest), "--dry-run"])
        self.assertEqual(code, 0)
        event = json.loads(out.getvalue())
        self.assertEqual(event["event"], "uninstall")
        self.assertTrue(event["dry_run"])
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            code = stage_install.main(["--uninstall", "--dest", str(self.root / "nothing")])
        self.assertEqual(code, 1)
        self.assertIn("INSTALL_DESTINATION_NOT_OWNED", err.getvalue())
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            stage_install.main(["--dry-run", "--dest", str(self.dest)])


class ReleaseDocsTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.layout = Path(temp.name)
        self.source = self.layout / "source"
        docs = self.source / "docs"
        docs.mkdir(parents=True)
        for name in ("PREVIEW_RELEASE", "SETUP", "SMOKE_TEST", "FAILURE_CODES", "COMPATIBILITY"):
            (docs / f"{name}.md").write_text("[help](HELP.md)\n", encoding="utf-8")
        (docs / "HELP.md").write_text("# Help\n", encoding="utf-8")
        (self.layout / "README.md").write_text(
            '[help](docs/HELP.md)\n[![badge](https://example.org)](docs/HELP.md)\n'
            '<a href="docs/HELP.md">Help</a>\n', encoding="utf-8",
        )
        self.notes = docs / "RELEASE_NOTES_v2.3.4.md"
        self.notes.write_text(
            '[help](HELP.md#help "details") [setup](SETUP.md) [site](https://example.org)\n'
            "[guide]: HELP.md\n```\n[example](missing.md)\n```\n", encoding="utf-8",
        )

    def stage(self, version="2.3.4"):
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            code = stage_install.main(["--stage-release-docs", str(self.layout), version])
        return code, err.getvalue()

    def test_recipe_stops_on_a_failed_document_check_before_archiving(self):
        recipe = (TOOLS.parent / "docs/PREVIEW_RELEASE.md").read_text(encoding="utf-8")
        self.assertRegex(recipe, r"(?m)^\$Version = .*assets/release_manifest\.json.*\.version$")
        layout = recipe.split("function New-WindowsReleaseLayout", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("python tools/stage_install.py --stage-release-docs $Layout $Version\n"
                      "    if ($LASTEXITCODE -ne 0) { throw", layout)
        self.assertNotIn("RELEASE_NOTES_v", layout)
        # The audit needs the whole export, and the SBOMs describe the finished layout (#5987).
        steps = ["--provenance-ledger $TrustedLedger", "--provenance-self-consistency", "--assets-once $Layout",
                 "--stage-release-docs $Layout", "tools/generate_sbom.py --package-dir $Bin", "tools/verify_sbom.py"]
        places = [layout.index(step, layout.index("Remove-Item -LiteralPath $ExportGit")) for step in steps]
        self.assertEqual(places, sorted(places))
        self.assertEqual([layout.count(step) for step in steps[2:]], [1, 1, 1, 1])

    def test_linux_start_page(self):
        player = self.layout / "bin/nakagawa_player"
        player.parent.mkdir(exist_ok=True)
        player.touch()
        self.assertEqual(self.stage(), (0, ""))
        page = (self.layout / "START HERE.txt").read_text(encoding="utf-8")
        self.assertIn("docs/RELEASE_NOTES_v2.3.4.md", page)
        self.assertIn("nakagawa_player.", page)
        self.assertNotRegex(page, r"ZIP|\.exe")

    def test_notes_pointer_and_offline_links_follow_the_version(self):
        original = self.notes.read_bytes()
        self.assertEqual(self.stage(), (0, ""))
        self.assertIn(r"docs\RELEASE_NOTES_v2.3.4.md", (self.layout / "START HERE.txt").read_text(encoding="utf-8"))
        staged = (self.layout / "docs" / self.notes.name).read_text(encoding="utf-8")
        self.assertIn('[help](../source/docs/HELP.md#help "details")', staged)
        self.assertIn("[guide]: ../source/docs/HELP.md", staged)
        self.assertIn("[setup](SETUP.md) [site](https://example.org)", staged)
        self.assertIn("[example](missing.md)", staged)
        readme = (self.layout / "README.md").read_text(encoding="utf-8")
        self.assertIn("[help](source/docs/HELP.md)", readme)
        self.assertIn("[![badge](https://example.org)](source/docs/HELP.md)", readme)
        self.assertIn('href="source/docs/HELP.md"', readme)
        self.assertEqual(self.notes.read_bytes(), original)

    def test_media_no_page_shows_stays_out_of_the_package(self):
        # #5987: the website's own clip and pictures. A page that only names a file does not keep it.
        media = self.source / "docs/media"
        (media / "old").mkdir(parents=True)
        shown = ("a b.png", "badge.png", "clip-page.mp4", "from-root.png", "html.png", "lines.png", "poster.png",
                 "ref.png", "shown.png", "site.png", "wide-2x.png", "wide.png")
        for name in (*shown, "named.png", "old/title.png", "rally.mp4"):
            (media / name).write_bytes(b"synthetic " + name.encode())
        (self.source / "docs/HELP.md").write_text(
            '# Help\n![shown](media/shown.png "title") [clip](media/clip-page.mp4#t=5)\n'
            '<img src="media/html.png">\n![space](<media/a%20b.png>)\n'
            '<source srcset="media/wide.png 1x, media/wide-2x.png 2x">\n<video poster="media/poster.png">\n'
            "[![badge](media/badge.png)](HELP.md)\n[ref]: media/ref.png\n", encoding="utf-8")
        (self.source / "NOTICE.md").write_text(
            "The file docs/media/named.png and `docs/media/rally.mp4` are on the website:\n"
            "[rally](https://example.org/media/rally.mp4)\n", encoding="utf-8")
        (self.source / "docs/index.html").write_text(
            '<img src="media/site.png" alt="">\n<img\n  alt="" src="media/lines.png">\n', encoding="utf-8")
        readme = self.layout / "README.md"
        readme.write_text(readme.read_text(encoding="utf-8") + "![root](docs/media/from-root.png)\n", encoding="utf-8")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(self.stage(), (0, ""))
        # From self.layout: contrib_check reads what a listing covers, and another class here has a self.source too.
        kept = sorted(path.relative_to(media).as_posix() for path in (self.layout / "source/docs/media").rglob("*")
                      if path.is_file())
        self.assertEqual(kept, sorted(shown))
        self.assertEqual(out.getvalue().splitlines(), [
            f"stage_install: left out source/docs/media/{name}; no page in the package shows it"
            for name in ("named.png", "old/title.png", "rally.mp4")])

    def test_no_page_of_the_repository_shows_a_file_the_packages_leave_out(self):
        # A form the link reader does not know (a style's url(), a new attribute) would lose a page its picture.
        repository = TOOLS.parent
        pages = [path for pattern in ("*.md", "docs/**/*.md", "docs/**/*.html") for path in repository.glob(pattern)]
        shown = {path for page in pages for path in stage_install.lint_docs.linked_files(page)}
        media = {path for path in (repository / "docs/media").rglob("*") if path.is_file()}
        self.assertTrue(media & shown)
        for path in sorted(media - shown):
            place = re.compile(r"""["'(<]\s*(?:\.\./)*(?:docs/)?media/""" + re.escape(path.name))
            self.assertEqual([page.name for page in pages if place.search(page.read_text(encoding="utf-8"))], [], path)

    def test_every_page_the_players_text_names_is_in_the_package_docs(self):
        # A card such as "docs/FAILURE_CODES.md, MIGRATION_PATH_TOO_LONG, has the steps" sends the
        # player to the ZIP's own docs folder, so each page it names is there, not only in source/.
        header = (TOOLS.parent / "src/ui/nk_ui_text.h").read_text(encoding="utf-8")
        literals = [token[1:-1] for token in re.findall(r'"(?:[^"\\\n]|\\.)*"|//[^\n]*|/\*.*?\*/', header, re.S)
                    if token.startswith('"')]
        named = sorted({name for text in literals for name in re.findall(r"\bdocs/([A-Za-z0-9_]+\.md)\b", text)})
        self.assertIn("FAILURE_CODES.md", named)
        for name in named:
            page = self.source / "docs" / name
            if not page.exists():
                page.write_text(f"# {name}\n", encoding="utf-8")
        self.assertEqual(self.stage(), (0, ""))
        missing = [name for name in named if not (self.layout / "docs" / name).is_file()]
        self.assertEqual(missing, [], "the player's text names these pages, but the ZIP's docs folder lacks them")

    def test_no_fallback_to_another_versions_notes(self):
        code, error = self.stage("2.3.5")
        self.assertEqual(code, 1)
        self.assertIn("RELEASE_NOTES_v2.3.5.md", error)

    def test_bin_notices_are_linked_before_attestation_and_only_read_afterwards(self):
        folder = self.layout / "bin"
        folder.mkdir()
        (self.source / "NOTICE.md").write_text("[help](docs/HELP.md)\n", encoding="utf-8")
        (self.source / "CREDITS.md").write_text("[notice](NOTICE.md)\n", encoding="utf-8")
        _add_notice_sources(self.source)
        (folder / "player.exe").write_bytes(b"MZ synthetic")
        with mock.patch.object(package_notices, "get_binary_imports", return_value=[]):
            stage_runtime_dlls.stage_runtime_dlls(
                folder, roots=[], search_dirs=[], runtime_manifest=True, imports_of=lambda _: [], repo_root=self.source,
            )
        for name in package_notices.PROJECT_NOTICE_FILES:
            self.assertIn("](../source/", (folder / name).read_text(encoding="utf-8"))
        notice = folder / "NOTICE.md"
        credits = folder / "CREDITS.md"
        originals = [p.read_bytes() for p in (notice, credits)]
        (self.source / "NOTICE.md").unlink()
        code, error = self.stage()
        self.assertEqual(code, 1)
        self.assertIn("NOTICE.md", error)
        (self.source / "NOTICE.md").write_text("# Notice\n", encoding="utf-8")
        self.assertEqual(self.stage(), (0, ""))
        self.assertEqual([p.read_bytes() for p in (notice, credits)], originals)

    def test_existing_file_outside_the_package_is_not_a_link_target(self):
        with tempfile.TemporaryDirectory(dir=self.layout) as nested:
            layout = Path(nested)
            shutil.copytree(self.source, layout / "source")
            (layout / "README.md").write_text("[parent](../README.md)", encoding="utf-8")
            with self.assertRaisesRegex(stage_install.InstallError, "escapes the tree"):
                stage_install.stage_release_docs(layout, "2.3.4")

    def test_the_packaged_readme_shows_its_large_pictures_from_the_source(self):
        """#5987: the ZIP held them a second time beside the README."""
        readme = TOOLS.parent / "README.md"
        pictures = set(re.findall(r'<img src="(docs/(?:images|media)/[^"]+)"', readme.read_text(encoding="utf-8")))
        self.assertTrue(pictures)
        recipe = (TOOLS.parent / "docs" / "PREVIEW_RELEASE.md").read_text(encoding="utf-8")
        copied, = re.findall(r"LiteralPath README\.md -Pattern '([^']+)'", recipe)
        large = {name for name in pictures if not re.fullmatch(copied, name)}
        self.assertTrue(any(name.startswith("docs/media/") for name in large))
        shutil.copytree(TOOLS.parent / "docs", self.source / "docs", dirs_exist_ok=True)
        shutil.copyfile(readme, self.layout / "README.md")
        for name in pictures - large:
            (self.layout / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(TOOLS.parent / name, self.layout / name)
        text = stage_install.lint_docs.relocate_doc_links(
            (self.layout / "README.md").read_text(encoding="utf-8"), "source", keep_local=self.layout)
        shown = set(re.findall(r'<img src="([^"]+)"', text))
        self.assertEqual({name for name in shown if "://" not in name},
                         {f"source/{name}" for name in large} | (pictures - large))
        for name in shown:
            self.assertTrue("://" in name or (self.layout / name).is_file(), name)

    def test_missing_link_in_each_part_of_the_package_stops_staging(self):
        for page in (self.notes, self.layout / "README.md", self.source / "docs/HELP.md"):
            with self.subTest(page=page):
                original = page.read_bytes()
                page.write_bytes(original + b"[bad](GONE.md)\n")
                code, error = self.stage()
                self.assertEqual(code, 1)
                self.assertIn("GONE.md", error)
                self.assertIn(page.name, error)
                page.write_bytes(original)


class AssetsOnceTests(unittest.TestCase):
    """A package holds the player's fonts, music and disc list once, in bin/assets (#5987). That a game build
    finds them there is tools/test_asset_index_c.py's to test (PackagedFontSourceTests)."""

    layout: Path
    before: dict[str, str]
    after: dict[str, str]
    printed: str

    @staticmethod
    def _digests(folder: Path) -> dict[str, str]:
        return {path.relative_to(folder).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
                for path in folder.rglob("*") if path.is_file()}

    @staticmethod
    def _stage_assets(target: Path, repo_root: Path) -> list[str]:
        staged: list[str] = stage_runtime_dlls.stage_runtime_dlls(target, roots=[], search_dirs=[], env={}, notices=False,
                                                                  include_ui_fonts=True, repo_root=repo_root)
        return staged

    @classmethod
    def setUpClass(cls) -> None:
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.layout = Path(temp.name) / "a package"
        stage_install.export_source(stage_install.ROOT, cls.layout / "source")
        cls._stage_assets(cls.layout / "bin", cls.layout / "source")
        cls.before = cls._digests(cls.layout / "source")
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            code = stage_install.main(["--assets-once", str(cls.layout)])
        assert code == 0
        cls.printed = output.getvalue()
        cls.after = cls._digests(cls.layout / "source")

    def test_only_second_copies_leave_source_and_every_licence_stays(self):
        gone = {name: digest for name, digest in self.before.items() if name not in self.after}
        self.assertEqual({**gone, **self.after}, self.before)
        shipped = self._digests(self.layout / "bin")
        self.assertEqual(gone, {name: digest for name, digest in shipped.items()
                                if name.endswith((".ogg", ".ttf", ".zip"))})
        self.assertEqual({Path(name).suffix for name in gone}, {".ogg", ".ttf", ".zip"})
        self.assertIn(f"{len(gone)} second copies", self.printed)
        for text in ("fonts/ui/geist/OFL.txt", "fonts/ui/manifest.json", "music/launcher/PROVENANCE.md",
                     "redump/PROVENANCE.md"):
            self.assertIn(f"assets/{text}", self.after)

    def test_a_player_built_from_the_package_gets_them_all(self):
        player = self.layout.parent / "player"
        self._stage_assets(player, self.layout / "source")
        self.assertEqual(self._digests(player), self._digests(self.layout / "bin"))

    def test_upgraded_source_uses_only_the_players_assets(self):
        source = self.layout / "source"
        music = source / stage_runtime_dlls.LAUNCHER_MUSIC_TRACK
        music.write_bytes(b"edited")
        self.addCleanup(music.unlink)
        player = self.layout.parent / "upgrade"
        self._stage_assets(player, source)
        self.assertEqual(self._digests(player), self._digests(self.layout / "bin"))
        # export_source reads HEAD. Exercise the pending changes too, before the first commit.
        for name in ("test_ui_font_assets.py", "test_disc_verify.py", "nk_core/disc_verify.py",
                     "test_ttf2pgf.py", "stage_runtime_dlls.py"):
            shutil.copyfile(TOOLS / name, source / "tools" / name)
        check = subprocess.run([sys.executable, "-m", "unittest", "tools.test_ui_font_assets",
                                "tools.test_disc_verify.BundledListTests", "tools.test_ttf2pgf.FontListPinTests",
                                "tools.test_ttf2pgf.LatinSourceCreditTests"], cwd=source, capture_output=True, text=True)
        self.assertEqual(check.returncode, 0, check.stderr)

    @unittest.skipUnless(shutil.which("cmake"), "CMake is unavailable")
    def test_cmake_stages_the_players_assets_after_an_upgrade(self):
        # Run the actual POST_BUILD commands on a tiny executable without the player's SDL dependencies.
        source = self.layout.parent / "cmake/source"
        shutil.copytree(self.layout / "bin", source.parent / "bin")
        (source.parent / "bin/assets/music/launcher/extra.ogg").touch()
        track = source / stage_runtime_dlls.LAUNCHER_MUSIC_TRACK
        track.parent.mkdir(parents=True)
        track.write_bytes(b"edited")
        script = (stage_install.ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        start = script.index("    set(NK_PLAYER_ASSETS ")
        commands = script[start:script.index("    if(WIN32)", start)]
        (source / "main.c").write_text("int main(void) { return 0; }", encoding="ascii")
        (source / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\nproject(stage C)\nadd_executable(nakagawa_player main.c)\n"
            + commands, encoding="utf-8")
        for args in (["-S", ".", "-B", "out"], ["--build", "out"]):
            result = subprocess.run(["cmake", *args], cwd=source, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        staged = next((source / "out").rglob("assets"))
        self.assertEqual(self._digests(staged), self._digests(self.layout / "bin/assets"))

    def test_an_install_holds_them_once_too(self):
        root = self.layout.parent / "install"
        repo = _fixture_repo(root)
        _add_player_assets(repo)
        for command in (["add", "-A"], ["commit", "-q", "-m", "assets"]):
            subprocess.run(["git", "-C", str(repo), *command], check=True, env=_fixture_git_env(), capture_output=True)
        player = root / "nakagawa_player.exe"
        player.write_bytes(b"player")
        for _update in range(2):
            stage_install.stage_install(root / "dest", player, repo=repo, stage_dlls=_nested_stager)
            self.assertEqual(stage_install.assets_held_twice(root / "dest"), [])
            self.assertTrue((root / "dest" / "bin" / stage_runtime_dlls.LAUNCHER_MUSIC_TRACK).is_file())
            self.assertFalse((root / "dest" / "source" / stage_runtime_dlls.LAUNCHER_MUSIC_TRACK).exists())
            self.assertTrue((root / "dest" / "source" / "assets" / "redump" / "PROVENANCE.md").is_file())

    def test_a_package_that_holds_an_asset_twice_is_refused_and_another_file_is_kept(self):
        root = self.layout.parent / "twice"
        stage = _make_stage(root, reverse=False, mtime=1_700_000_000)
        for folder in ("bin", "source"):
            for name in ("same.ttf", "other.ttf"):
                path = stage / folder / "assets" / "fonts" / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b"same" if name == "same.ttf" else folder.encode())
        def pack() -> None:
            stage_install.write_portable_zip(stage, root / "out.zip", source_date_epoch=_EPOCH,
                                             verify_runtime=_no_runtime_check,
                                             artifact_reference=_reference_pins(stage, root / "pins.json"))
        with self.assertRaisesRegex(stage_install.InstallError,
                                    "PORTABLE_ASSET_TWICE: bin/ holds source/assets/fonts/other.ttf too"):
            pack()
        self.assertEqual(stage_install.keep_assets_once(stage), 1)
        self.assertFalse((stage / "source" / "assets" / "fonts" / "same.ttf").exists())
        self.assertTrue((stage / "source" / "assets" / "fonts" / "other.ttf").is_file())
        with self.assertRaisesRegex(stage_install.InstallError, "PORTABLE_ASSET_TWICE"):
            pack()
        (stage / "source" / "assets" / "fonts" / "other.ttf").unlink()
        pack()

    def test_the_recipe_audits_the_whole_source_before_it_takes_them_out(self):
        recipe = (TOOLS.parent / "docs" / "PREVIEW_RELEASE.md").read_text(encoding="utf-8")
        layout = recipe.split("function New-WindowsReleaseLayout", 1)[1].split("\n}\n", 1)[0]
        audit = "python tools/publish_audit.py --candidate-root $Source --candidate-tree --public-scope --provenance-"
        steps = [f"{audit}ledger $TrustedLedger\n    if ($LASTEXITCODE -ne 0) {{ throw",
                 f"{audit}self-consistency\n    if ($LASTEXITCODE -ne 0) {{ throw",
                 "python tools/stage_install.py --assets-once $Layout\n    if ($LASTEXITCODE -ne 0) { throw",
                 "python tools/stage_install.py --stage-release-docs $Layout $Version\n"]
        places = [layout.find(step) for step in steps]
        self.assertNotIn(-1, places)
        self.assertEqual(places, sorted(places))
        linux = recipe.split("### Linux archive", 1)[1].split("\n### ", 1)[0]
        self.assertIn("python3 tools/stage_install.py --assets-once <layout>", linux)


class ReleaseAssetContractTests(unittest.TestCase):
    """One player archive per platform, with the installer as a ranked exception (#1876)."""

    def _codes(self, names):
        return sorted(problem.split(":", 1)[0] for problem in stage_install.check_release_assets(names))

    def test_the_documented_release_passes(self):
        self.assertEqual(stage_install.check_release_assets(_GOOD_ASSETS), [])
        # The signature is optional: a release without it falls back to its page in the player.
        self.assertEqual(stage_install.check_release_assets([n for n in _GOOD_ASSETS if "minisig" not in n]), [])
        # The post-quantum .minisig2 (#3949) sits beside the .minisig; a name filter drops it like the
        # .minisig, and it needs the checksum file and the archive like the .minisig.
        self.assertEqual(stage_install.check_release_assets(_GOOD_ASSETS + [f"{_PLAYER}.sha256.minisig2"]), [])
        self.assertTrue(stage_install.is_auxiliary_asset(f"{_PLAYER}.sha256.minisig2"))
        self.assertEqual(self._codes([n for n in _GOOD_ASSETS if n != f"{_PLAYER}.sha256"]
                                     + [f"{_PLAYER}.sha256.minisig2"]),
                         ["ASSET_CHECKSUM_MISSING", "ASSET_ORPHAN", "ASSET_ORPHAN"])
        self.assertEqual(self._codes(_GOOD_ASSETS + [f"{_PLAYER}.sha256.minisig3"]), ["ASSET_NAME_UNKNOWN"])

    def test_linux_archive_and_checksum_are_accepted(self):
        linux = f"nakagawa-recomp-{_V}-linux-x64.tar.gz"
        self.assertEqual(self._codes(_GOOD_ASSETS + [linux, f"{linux}.sha256"]), [])
        self.assertEqual(self._codes(_GOOD_ASSETS + [linux, f"{linux}.sha256", f"{linux}.sha256.minisig"]), [])
        self.assertEqual(self._codes(_GOOD_ASSETS + [linux]), ["ASSET_CHECKSUM_MISSING"])
        self.assertEqual(self._codes(_GOOD_ASSETS + [f"{linux}.sha256"]), ["ASSET_ORPHAN"])
        self.assertEqual(self._codes(_GOOD_ASSETS + [linux, f"{linux}.sha256.minisig"]),
                         ["ASSET_CHECKSUM_MISSING", "ASSET_ORPHAN"])

    def test_linux_archive_does_not_replace_windows_zip(self):
        linux = f"nakagawa-recomp-{_V}-linux-x64.tar.gz"
        self.assertEqual(self._codes(_GOOD_ASSETS[3:] + [linux, f"{linux}.sha256"]), ["ASSET_PLAYER_MISSING"])

    def test_two_linux_archives_fail(self):
        linux = f"nakagawa-recomp-{_V}-linux-x64.tar.gz"
        other = "nakagawa-recomp-0.0.1-linux-x64.tar.gz"
        self.assertEqual(self._codes(_GOOD_ASSETS + [linux, f"{linux}.sha256", other, f"{other}.sha256"]),
                         ["ASSET_PLATFORM_DUPLICATE", "ASSET_VERSION_MIXED"])

    def test_unlisted_linux_archive_names_fail(self):
        for suffix in ("linux-arm64.tar.gz", "linux-x64.tgz", "linux-x64.zip", "windows-x64.tar.gz"):
            with self.subTest(suffix=suffix):
                archive = f"nakagawa-recomp-{_V}-{suffix}"
                self.assertEqual(self._codes(_GOOD_ASSETS + [archive, f"{archive}.sha256"]),
                                 ["ASSET_FILTER_MISMATCH", "ASSET_NAME_UNKNOWN", "ASSET_SECOND_ARCHIVE"])

    def test_android_apk_alongside_desktop_downloads_before_and_after_signing(self):
        apk = f"nakagawa-recomp-{_V}-android-arm64.apk"
        linux = f"nakagawa-recomp-{_V}-linux-x64.tar.gz"
        names = [n for n in _GOOD_ASSETS if "minisig" not in n] + _SETUP_ASSETS
        names += [linux, f"{linux}.sha256", apk, f"{apk}.sha256"]
        self.assertEqual(stage_install.main(["--check-assets", *names]), 0)
        names += [f"{asset}.sha256.{sig}" for asset in (_PLAYER, apk) for sig in ("minisig", "minisig2")]
        self.assertEqual(stage_install.main(["--check-assets", *names]), 0)

    def test_two_apk_paths_with_the_same_release_name_fail(self):
        apk = f"nakagawa-recomp-{_V}-android-arm64.apk"
        paths = [f"one/{apk}", f"two/{apk}", f"{apk}.sha256"]
        with contextlib.redirect_stderr(io.StringIO()) as errors:
            self.assertEqual(stage_install.main(["--check-assets", *_GOOD_ASSETS, *paths]), 1)
        self.assertIn("ASSET_PLATFORM_DUPLICATE: android-arm64", errors.getvalue())

    def test_android_apk_requires_its_own_checksum_and_matching_version(self):
        apk = f"nakagawa-recomp-{_V}-android-arm64.apk"
        pair = [apk, f"{apk}.sha256"]
        self.assertEqual(self._codes(_GOOD_ASSETS + [apk]), ["ASSET_CHECKSUM_MISSING"])
        self.assertEqual(self._codes(_GOOD_ASSETS + [pair[1]]), ["ASSET_ORPHAN"])
        self.assertEqual(self._codes(_GOOD_ASSETS + [apk, f"{apk}.sha256.minisig2"]),
                         ["ASSET_CHECKSUM_MISSING", "ASSET_ORPHAN"])
        self.assertEqual(self._codes(_GOOD_ASSETS[3:] + pair), ["ASSET_PLAYER_MISSING"])
        self.assertEqual(self._codes(_GOOD_ASSETS[:3] + pair), ["ASSET_SOURCE_MISSING"])
        other = "nakagawa-recomp-0.0.1-android-arm64.apk"
        self.assertEqual(self._codes(_GOOD_ASSETS + [other, f"{other}.sha256"]), ["ASSET_VERSION_MIXED"])
        self.assertEqual(self._codes(_GOOD_ASSETS + pair + [other, f"{other}.sha256"]),
                         ["ASSET_PLATFORM_DUPLICATE", "ASSET_VERSION_MIXED"])
        for extra in ("app-debug.apk", f"nakagawa-recomp-{_V}-android-x86.apk", f"{apk}.sha256.minisig3"):
            with self.subTest(extra=extra):
                self.assertEqual(self._codes(_GOOD_ASSETS + pair + [extra]), ["ASSET_NAME_UNKNOWN"])

    def test_the_recipe_names_what_the_contract_accepts(self):
        recipe = (TOOLS.parent / "docs" / "PREVIEW_RELEASE.md").read_text(encoding="utf-8")
        for template in ("nakagawa-recomp-$Version-windows-x64.zip", "nakagawa-recomp-$Version-prerequisite-sources.zip"):
            self.assertIn(template, recipe)
        self.assertIn("--check-assets", recipe)
        self.assertIn("nakagawa-recomp-$Version-windows-x64-setup.exe", recipe)

    def test_the_installer_is_allowed_only_beside_the_zip(self):
        # #2208: a launcher ranks a ZIP ahead of an .exe, so the ZIP stays the one candidate.
        self.assertEqual(stage_install.check_release_assets(_GOOD_ASSETS + _SETUP_ASSETS), [])
        self.assertEqual(stage_install.check_release_assets(_GOOD_ASSETS + _SETUP_ASSETS + [f"{_SETUP}.sha256.minisig"]),
                         [])
        self.assertEqual(self._codes(_GOOD_ASSETS + [_SETUP]), ["ASSET_CHECKSUM_MISSING"])
        self.assertEqual(self._codes(_GOOD_ASSETS + [f"{_SETUP}.sha256"]), ["ASSET_ORPHAN"])
        self.assertEqual(self._codes(_GOOD_ASSETS + _SETUP_ASSETS + [f"{_SETUP}.sha256.minisig"][:0]
                                     + ["nakagawa-recomp-0.0.2-windows-x64-setup.exe.bak"]), ["ASSET_NAME_UNKNOWN"])
        # Without the ZIP the installer would be the only download, which no launcher or update flow expects.
        no_zip = [n for n in _GOOD_ASSETS if not n.startswith(_PLAYER)] + _SETUP_ASSETS
        self.assertEqual(self._codes(no_zip), ["ASSET_INSTALLER_WITHOUT_ZIP", "ASSET_PLAYER_MISSING"])
        # The installer carries the ZIP's version.
        other = "nakagawa-recomp-0.0.1-windows-x64-setup.exe"
        self.assertEqual(self._codes(_GOOD_ASSETS + [other, f"{other}.sha256"]),
                         ["ASSET_INSTALLER_WITHOUT_ZIP", "ASSET_VERSION_MIXED"])
        # Only the contract's installer name: a second installer, another platform's or an msi are not listed.
        self.assertEqual(self._codes(_GOOD_ASSETS + _SETUP_ASSETS + ["nakagawa-recomp-0.0.2-windows-x64-setup.msi"]),
                         ["ASSET_FILTER_MISMATCH", "ASSET_SECOND_ARCHIVE"])
        self.assertEqual(self._codes(_GOOD_ASSETS + _SETUP_ASSETS + ["nakagawa-recomp-0.0.2-windows-arm64-setup.exe"]),
                         ["ASSET_FILTER_MISMATCH", "ASSET_SECOND_ARCHIVE"])

    def test_two_archives_for_one_platform_fail(self):
        self.assertEqual(self._codes(_GOOD_ASSETS + ["nakagawa-recomp-0.0.2-windows-x64.zip.bak"]),
                         ["ASSET_NAME_UNKNOWN"])
        self.assertEqual(self._codes(_GOOD_ASSETS + ["nakagawa-recomp-0.0.2-portable.zip"]),
                         ["ASSET_FILTER_MISMATCH", "ASSET_SECOND_ARCHIVE"])
        self.assertEqual(self._codes(_GOOD_ASSETS + ["nakagawa-recomp-0.0.2-windows-x64-installer.exe"]),
                         ["ASSET_FILTER_MISMATCH", "ASSET_SECOND_ARCHIVE"])

    def test_a_missing_platform_token_fails(self):
        names = ["nakagawa-recomp-0.0.2.zip", "nakagawa-recomp-0.0.2.zip.sha256"]
        self.assertIn("ASSET_PLAYER_MISSING", self._codes(names))
        self.assertIn("ASSET_SECOND_ARCHIVE", self._codes(names))

    def test_a_checksum_a_name_filter_would_keep_fails(self):
        # "checksums.txt" is listed nowhere in the contract, and a name without a checksum word is no checksum file.
        self.assertEqual(self._codes(_GOOD_ASSETS + ["hashes.txt"]), ["ASSET_NAME_UNKNOWN"])
        self.assertEqual(self._codes([_PLAYER, "nakagawa-recomp-0.0.2-windows-x64.zip.hash"]),
                         ["ASSET_CHECKSUM_MISSING", "ASSET_NAME_UNKNOWN", "ASSET_SOURCE_MISSING"])

    def test_a_player_name_a_filter_would_drop_fails(self):
        names = ["nakagawa-recomp-0.0.2-windows-x64-debug.zip"]
        self.assertTrue(stage_install.is_auxiliary_asset(names[0]))
        self.assertIn("ASSET_PLAYER_MISSING", self._codes(names))

    def test_missing_checksum_orphans_and_mixed_versions_fail(self):
        self.assertEqual(self._codes(_GOOD_ASSETS[:1] + _GOOD_ASSETS[3:]), ["ASSET_CHECKSUM_MISSING"])
        self.assertEqual(self._codes([n for n in _GOOD_ASSETS if n != _PLAYER]),
                         ["ASSET_ORPHAN", "ASSET_ORPHAN", "ASSET_PLAYER_MISSING"])
        mixed = "nakagawa-recomp-0.0.1-prerequisite-sources.zip"
        self.assertEqual(self._codes(_GOOD_ASSETS[:3] + [mixed, f"{mixed}.sha256"]), ["ASSET_VERSION_MIXED"])

    def test_the_source_archive_and_its_checksum_are_required(self):
        # Review of #1915: a ZIP and its checksum alone, or a source archive without its checksum, passed.
        self.assertEqual(self._codes(_GOOD_ASSETS[:2]), ["ASSET_SOURCE_MISSING"])
        self.assertEqual(self._codes(_GOOD_ASSETS[:4]), ["ASSET_CHECKSUM_MISSING"])
        self.assertEqual(self._codes(_GOOD_ASSETS + ["nakagawa-recomp-0.0.2-prerequisite-sources.zip.bak"]),
                         ["ASSET_NAME_UNKNOWN"])

    def test_a_folder_that_also_holds_the_staged_tree_is_named_by_files_instead(self):
        with tempfile.TemporaryDirectory() as raw:
            folder = Path(raw)
            (folder / "nakagawa-recomp-0.0.2-windows-x64").mkdir()
            files = []
            for name in _GOOD_ASSETS:
                (folder / name).write_bytes(b"")
                files.append(str(folder / name))
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(stage_install.main(["--check-assets", str(folder)]), 1)
            self.assertEqual(stage_install.main(["--check-assets", *files]), 0)

    def test_a_second_platform_is_two_archives_only_when_the_contract_lists_it(self):
        self.assertEqual(self._codes(_GOOD_ASSETS + ["nakagawa-recomp-0.0.2-linux-x64.zip"]),
                         ["ASSET_FILTER_MISMATCH", "ASSET_SECOND_ARCHIVE"])

    def test_the_command_line_reads_a_release_folder(self):
        with tempfile.TemporaryDirectory() as raw:
            folder = Path(raw)
            for name in _GOOD_ASSETS:
                (folder / name).write_bytes(b"")
            self.assertEqual(stage_install.main(["--check-assets", str(folder)]), 0)
            (folder / "nakagawa-recomp-0.0.2-windows-arm64.zip").write_bytes(b"")
            with contextlib.redirect_stderr(io.StringIO()) as stderr:
                self.assertEqual(stage_install.main(["--check-assets", str(folder)]), 1)
            self.assertIn("ASSET_SECOND_ARCHIVE", stderr.getvalue())


class PlayerBuildIdentityTests(unittest.TestCase):
    """player_build_identity reads mk/pipeline.mk's .player-identity-<commit>-<epoch> stamps."""

    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.addCleanup(self._temp.cleanup)
        self.build_dir = Path(self._temp.name) / "build"
        self.build_dir.mkdir()
        self.player = self.build_dir / "nakagawa_player.exe"
        self.player.write_bytes(b"MZplayer")
        os.utime(self.player, (2000, 2000))

    def _touch_stamp(self, name: str, mtime: int) -> Path:
        stamp = Path(self.build_dir) / name
        stamp.write_bytes(b"")
        os.utime(stamp, (mtime, mtime))
        return stamp

    def test_stamp_for_exported_commit_not_newer_than_executable_is_built_for(self):
        exported = "abcdef1" + "0" * 33
        stamp = self._touch_stamp(".player-identity-abcdef1-1790812800", 1000)
        result = stage_install.player_build_identity(self.player, exported)
        self.assertEqual(result.status, stage_install.PLAYER_BUILD_BUILT_FOR)
        self.assertEqual(result.commit, "abcdef1")
        # Equal mtime: the executable is not older than the stamp.
        os.utime(stamp, (2000, 2000))
        result = stage_install.player_build_identity(self.player, exported)
        self.assertEqual(result.status, stage_install.PLAYER_BUILD_BUILT_FOR)
        self.assertEqual(result.commit, "abcdef1")

    def test_stamp_for_different_commit_not_newer_than_executable_is_built_for_other(self):
        exported = "abcdef1" + "0" * 33
        self._touch_stamp(".player-identity-deadbee-1790812800", 1000)
        result = stage_install.player_build_identity(self.player, exported)
        self.assertEqual(result.status, stage_install.PLAYER_BUILD_BUILT_FOR_OTHER)
        self.assertEqual(result.commit, "deadbee")

    def test_newest_stamp_not_newer_than_executable_wins(self):
        exported = "abcdef1" + "0" * 33
        self._touch_stamp(".player-identity-abcdef1-1790812800", 1000)
        self._touch_stamp(".player-identity-deadbee-1790812900", 1500)
        result = stage_install.player_build_identity(self.player, exported)
        self.assertEqual(result.status, stage_install.PLAYER_BUILD_BUILT_FOR_OTHER)
        self.assertEqual(result.commit, "deadbee")

        # When the matching stamp is newer (still <= exe), it wins instead.
        os.utime(self.build_dir / ".player-identity-abcdef1-1790812800", (1800, 1800))
        result = stage_install.player_build_identity(self.player, exported)
        self.assertEqual(result.status, stage_install.PLAYER_BUILD_BUILT_FOR)
        self.assertEqual(result.commit, "abcdef1")

    def test_stamp_newer_than_executable_with_no_older_stamp_is_built_for_other(self):
        exported = "abcdef1" + "0" * 33
        self._touch_stamp(".player-identity-abcdef1-1790812800", 3000)
        result = stage_install.player_build_identity(self.player, exported)
        self.assertEqual(result.status, stage_install.PLAYER_BUILD_BUILT_FOR_OTHER)
        self.assertIsNone(result.commit)

    def test_no_stamp_beside_executable_is_unknown(self):
        exported = "abcdef1" + "0" * 33
        result = stage_install.player_build_identity(self.player, exported)
        self.assertEqual(result.status, stage_install.PLAYER_BUILD_UNKNOWN)
        self.assertIsNone(result.commit)

    def test_stamp_with_no_epoch_still_identifies_commit(self):
        exported = "abcdef1" + "0" * 33
        self._touch_stamp(".player-identity-abcdef1-none", 1000)
        result = stage_install.player_build_identity(self.player, exported)
        self.assertEqual(result.status, stage_install.PLAYER_BUILD_BUILT_FOR)
        self.assertEqual(result.commit, "abcdef1")
        other = stage_install.player_build_identity(self.player, "1111111" + "0" * 33)
        self.assertEqual(other.status, stage_install.PLAYER_BUILD_BUILT_FOR_OTHER)
        self.assertEqual(other.commit, "abcdef1")

    def test_stamp_with_no_commit_is_unknown(self):
        exported = "abcdef1" + "0" * 33
        for name in (".player-identity-none-1790812800", ".player-identity-none-none"):
            with self.subTest(name=name):
                for existing in self.build_dir.glob(".player-identity-*"):
                    existing.unlink()
                self._touch_stamp(name, 1000)
                result = stage_install.player_build_identity(self.player, exported)
                self.assertEqual(result.status, stage_install.PLAYER_BUILD_UNKNOWN)
                self.assertIsNone(result.commit)

    def test_prefix_comparison_and_malformed_stamps_are_handled(self):
        (self.build_dir / ".player-identity-deadbee-1790812800").mkdir()  # directory, ignored
        self._touch_stamp(".player-identity-nothex!-1790812800", 1000)
        self._touch_stamp(".player-identity-deadbee-badepoch", 1000)
        self.assertEqual(
            stage_install.player_build_identity(self.player, "abcdef1" + "0" * 33).status,
            stage_install.PLAYER_BUILD_UNKNOWN,
        )
        # Prefix match works in either direction (7-char stamp vs 40-char commit, or 40-char stamp vs 7-char).
        self._touch_stamp(".player-identity-" + ("abcdef1" + "2" * 33) + "-1790812800", 1000)
        result = stage_install.player_build_identity(self.player, "abcdef1")
        self.assertEqual(result.status, stage_install.PLAYER_BUILD_BUILT_FOR)
        self.assertEqual(result.commit, "abcdef1" + "2" * 33)

    def test_make_writes_the_stamp_beside_the_player_that_this_check_reads(self):
        """The check is only as good as the Make rule: the stamp sits beside the player and gates its link."""
        makefile = read_makefile(stage_install.ROOT)
        self.assertIn("PLAYER_EXE ?= $(BUILD_ROOT)/nakagawa_player$(EXE_EXT)", makefile)
        self.assertIn("PLAYER_IDENTITY_STAMP := $(BUILD_ROOT)/.player-identity-", makefile)
        start = makefile.index("\n$(PLAYER_EXE): $(PLAYER_SRCS)")
        self.assertIn("$(PLAYER_IDENTITY_STAMP)", makefile[start:makefile.index("\n", start + 1)])
        # A new stamp deletes the older ones, so the newest stamp is the build's commit.
        self.assertIn("glob('.player-identity-*')", makefile)


class PlayerSourceCommitEnforcementTests(unittest.TestCase):
    """stage_install() and main() enforce player/source commit match before touching dest."""

    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.addCleanup(self._temp.cleanup)
        self.root = Path(self._temp.name)
        self.repo = _fixture_repo(self.root)
        self.head = subprocess.run(
            ["git", "-C", str(self.repo), "rev-parse", "HEAD"],
            check=True, env=_fixture_git_env(), capture_output=True, text=True,
        ).stdout.strip()
        self.build_dir = self.root / "build"
        self.build_dir.mkdir()
        self.player = self.build_dir / "nakagawa_player.exe"
        self.player.write_bytes(b"MZplayer")
        os.utime(self.player, (2000, 2000))

    def _touch_stamp(self, name: str, mtime: int) -> Path:
        stamp = Path(self.build_dir) / name
        stamp.write_bytes(b"")
        os.utime(stamp, (mtime, mtime))
        return stamp

    def test_mismatch_is_refused_with_both_commits_and_dest_untouched(self):
        self._touch_stamp(".player-identity-deadbee-1790812800", 1000)
        dest = self.root / "install"
        with self.assertRaises(stage_install.InstallError) as caught:
            stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        message = str(caught.exception)
        self.assertIn("INSTALL_PLAYER_SOURCE_MISMATCH", message)
        self.assertIn("deadbee", message)
        self.assertIn(self.head[:7], message)
        self.assertFalse(dest.exists())

    def test_unknown_stamp_warns_and_stages_with_null_player_commit(self):
        dest = self.root / "install"
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            record = stage_install.stage_install(dest, self.player, repo=self.repo, stage_dlls=_fake_stager)
        self.assertIn("WARNING", err.getvalue())
        self.assertEqual(record["source_commit"], self.head)
        self.assertIn("player_commit", record)
        self.assertIsNone(record["player_commit"])
        marker = json.loads((dest / stage_install.MARKER).read_text(encoding="utf-8"))
        self.assertIsNone(marker["player_commit"])

    def test_override_turns_mismatch_refusal_into_warning_and_records_player_commit(self):
        self._touch_stamp(".player-identity-deadbee-1790812800", 1000)
        dest = self.root / "install"
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            record = stage_install.stage_install(
                dest, self.player, repo=self.repo, stage_dlls=_fake_stager,
                allow_player_source_mismatch=True,
            )
        self.assertIn("WARNING", err.getvalue())
        self.assertIn("INSTALL_PLAYER_SOURCE_MISMATCH", err.getvalue())
        self.assertEqual(record["player_commit"], "deadbee")
        marker = json.loads((dest / stage_install.MARKER).read_text(encoding="utf-8"))
        self.assertEqual(marker["player_commit"], "deadbee")

    def _run_main(self, dest: Path, *extra_args: str) -> tuple[int, str, str]:
        real_stage = stage_install.stage_install
        out, err = io.StringIO(), io.StringIO()

        def bound_stage(d, p, *, revision="HEAD", allow_player_source_mismatch=False):
            return real_stage(
                d, p, repo=self.repo, revision=revision, stage_dlls=_fake_stager,
                allow_player_source_mismatch=allow_player_source_mismatch,
            )

        with mock.patch.object(stage_install, "stage_install", side_effect=bound_stage), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = stage_install.main(["--dest", str(dest), "--player", str(self.player), *extra_args])
        return code, out.getvalue(), err.getvalue()

    def test_matching_older_stamp_stages_cleanly_without_warning(self):
        self._touch_stamp(f".player-identity-{self.head[:7]}-1790812800", 1000)
        dest = self.root / "install"
        code, out, err = self._run_main(dest)
        self.assertEqual(code, 0, err)
        self.assertEqual(err, "")
        self.assertIn(self.head[:12], out)
        self.assertEqual((dest / "bin" / "nakagawa_player.exe").read_bytes(), b"MZplayer")
        self.assertTrue((dest / "source" / "tools" / "nk_cli.py").is_file())
        marker = json.loads((dest / stage_install.MARKER).read_text(encoding="utf-8"))
        self.assertEqual(marker["source_commit"], self.head)
        self.assertEqual(marker["player_commit"], self.head[:7])

    def test_mismatch_via_cli_exits_1_and_leaves_existing_install_untouched(self):
        # Stage a valid initial install first.
        self._touch_stamp(f".player-identity-{self.head[:7]}-1790812800", 1000)
        dest = self.root / "install"
        code, _, err = self._run_main(dest)
        self.assertEqual(code, 0, err)
        before_exe = (dest / "bin" / "nakagawa_player.exe").read_bytes()
        before_marker = (dest / stage_install.MARKER).read_text(encoding="utf-8")

        # Now replace the stamp with one for another commit and mutate the player bytes.
        (self.build_dir / f".player-identity-{self.head[:7]}-1790812800").unlink()
        self._touch_stamp(".player-identity-deadbee-1790812800", 1000)
        self.player.write_bytes(b"MZstale")
        os.utime(self.player, (2000, 2000))

        code, _, err = self._run_main(dest)
        self.assertEqual(code, 1)
        self.assertIn("INSTALL_PLAYER_SOURCE_MISMATCH", err)
        self.assertIn("deadbee", err)
        self.assertIn(self.head, err)
        self.assertEqual((dest / "bin" / "nakagawa_player.exe").read_bytes(), before_exe)
        self.assertEqual((dest / stage_install.MARKER).read_text(encoding="utf-8"), before_marker)
        self.assertEqual([p.name for p in dest.iterdir() if p.name.startswith(".staging")], [])

    def test_stamp_for_exported_commit_newer_than_executable_is_refused(self):
        """A stamp newer than the player means Make started a rebuild that did not finish."""
        self._touch_stamp(f".player-identity-{self.head[:7]}-1790812800", 3000)
        dest = self.root / "install"
        code, _, err = self._run_main(dest)
        self.assertEqual(code, 1)
        self.assertIn("INSTALL_PLAYER_SOURCE_MISMATCH", err)
        self.assertIn(self.head, err)
        self.assertFalse(dest.exists())

        # Override turns the unfinished-build refusal into a warning and leaves player_commit null.
        code, _, err = self._run_main(dest, "--allow-player-source-mismatch")
        self.assertEqual(code, 0, err)
        self.assertIn("WARNING", err)
        self.assertIn("INSTALL_PLAYER_SOURCE_MISMATCH", err)
        marker = json.loads((dest / stage_install.MARKER).read_text(encoding="utf-8"))
        self.assertIsNone(marker["player_commit"])

    def test_no_stamp_via_cli_warns_and_stages(self):
        dest = self.root / "install"
        code, _, err = self._run_main(dest)
        self.assertEqual(code, 0, err)
        self.assertIn("WARNING", err)
        self.assertTrue((dest / "bin" / "nakagawa_player.exe").is_file())
        marker = json.loads((dest / stage_install.MARKER).read_text(encoding="utf-8"))
        self.assertEqual(marker["source_commit"], self.head)
        self.assertIsNone(marker["player_commit"])

    def test_cli_override_turns_mismatch_refusal_into_warning(self):
        self._touch_stamp(".player-identity-deadbee-1790812800", 1000)
        dest = self.root / "install"
        code, _, err = self._run_main(dest, "--allow-player-source-mismatch")
        self.assertEqual(code, 0, err)
        self.assertIn("WARNING", err)
        self.assertIn("INSTALL_PLAYER_SOURCE_MISMATCH", err)
        self.assertIn("deadbee", err)
        self.assertTrue((dest / "bin" / "nakagawa_player.exe").is_file())
        marker = json.loads((dest / stage_install.MARKER).read_text(encoding="utf-8"))
        self.assertEqual(marker["source_commit"], self.head)
        self.assertEqual(marker["player_commit"], "deadbee")

    def test_help_documents_allow_player_source_mismatch(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), self.assertRaises(SystemExit) as caught:
            stage_install.main(["--help"])
        self.assertEqual(caught.exception.code, 0)
        self.assertIn("--allow-player-source-mismatch", out.getvalue())

    def test_setup_doc_mentions_allow_player_source_mismatch(self):
        setup_doc = (stage_install.ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        self.assertIn("--allow-player-source-mismatch", setup_doc)
        self.assertIn("INSTALL_PLAYER_SOURCE_MISMATCH", setup_doc)


class ReproducibleBuildTests(unittest.TestCase):
    def test_player_links_carry_the_reproducible_link_flag(self):
        """Without it the PE header holds the link time and two builds of one commit differ (#324)."""
        makefile = read_makefile(stage_install.ROOT)
        for target in ("$(PLAYER_EXE):", "$(PLAYER_UI_TEST_EXE):"):
            start = makefile.index(f"\n{target} $(PLAYER_SRCS)")
            recipe = makefile[start:makefile.index("\n\n", start)]
            self.assertIn("$(REPRODUCIBLE_LINK_FLAG)", recipe, target)


if __name__ == "__main__":
    unittest.main()
