# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Fail-closed preparation regressions, and the archive-disc staging route.

Every fixture is generated in-process from synthetic bytes: no retail disc,
archive, module, texture, name, or hash appears in this file.

The suite pins the claims the Python preparation route previously got wrong:

* a ``claphanz_xb`` profile is never staged by Python: without the native
  player's staging transaction it is refused before any filesystem mutation,
  even when archive bytes (including truncated FST, unsafe member path, or
  decode-failure payloads) are present on the disc, and with it the disc is
  handed to that transaction, never promoted as READY on the strength of a
  Python-side no-op;
* the Python preparation route never imports ``xb_probe``, and a previous
  install survives every refused or failed preparation untouched;
* required-output completeness is checked before atomic promotion: a manifest
  that is not attributable to the selected disc, a staging write failure, or a
  promotion rename failure all fail the transaction with the previous install
  intact;
* the documented ``python tools/nk_cli.py prepare ...`` invocation fails
  closed instead of reporting success for blocked or unsupported work, and
  sets up an archive disc through the player's staging transaction (the same
  one the setup wizard runs) when the player is built.
"""

from __future__ import annotations

import contextlib
import errno
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

from nk_core import (  # noqa: E402
    PreparationEngine,
    PreparationResult,
    ProgressEvent,
    TitleProfile,
    TitleRegistry,
)
import nk_core.prep_engine as prep_engine  # noqa: E402
from nk_core.types import IsoMetadata  # noqa: E402
from nk_core.prep_engine import NativeTitleStager, PLAYER_EXECUTABLE  # noqa: E402
from test_extract_xb_security import _make_raw_archive  # noqa: E402
from test_nk_core import _create_mock_iso  # noqa: E402
from test_xb_probe import _make_archive  # noqa: E402
from xb_probe import XBCompression  # noqa: E402


TOOLS_DIR = Path(__file__).resolve().parent
BUILT_PLAYER = TOOLS_DIR.parent / "build" / PLAYER_EXECUTABLE
CLAPHANZ_ISO = "TEST90001"
RAW_ISO = "TEST00001"
UNSUPPORTED_ISO = "ULUS12345"


def _claphanz_registry() -> TitleRegistry:
    registry = TitleRegistry(include_defaults=True)
    registry.register(
        TitleProfile(
            id="claphanz-synthetic-v1",
            name="ClapHanz Synthetic",
            disc_ids=[CLAPHANZ_ISO],
            regions=["TEST"],
            archive_format="claphanz_xb",
            archive_relpath="UMD_DATA/xbdata",
            save_namespace=CLAPHANZ_ISO,
        )
    )
    return registry


def _iso_with_payload(path: Path, payload: bytes, disc_id: str) -> None:
    """Build a synthetic ISO that additionally carries ``payload`` bytes.

    The appended bytes stand in for archive content present on the disc. No ISO
    directory extraction exists on the Python route, so the payload must never
    become evidence of a completed archive stage.
    """
    _create_mock_iso(path, disc_id=disc_id)
    with open(path, "ab") as handle:
        handle.write(payload)


def _hostile_xb_payloads() -> dict[str, bytes]:
    valid = _make_archive([("data/ok.bin", b"synthetic member", XBCompression.NONE)])
    return {
        "truncated_fst": valid[:24],
        "unsafe_path": _make_archive(
            [("../escape.bin", b"synthetic escape attempt", XBCompression.NONE)]
        ),
        "decode_failure": _make_raw_archive(
            [("data/bad.bin", 64, XBCompression.LZS, b"\xff\xfe not an LZS stream")]
        ),
    }


class _ImportBlocker:
    """A meta-path finder that refuses one module name, for import-failure tests."""

    def __init__(self, name: str) -> None:
        self.name = name
        self.attempts: list[str] = []

    def find_spec(self, fullname, path=None, target=None):
        if fullname == self.name or fullname.startswith(self.name + "."):
            self.attempts.append(fullname)
            raise ImportError(f"{fullname} must not be imported during preparation")
        return None


class PreparationFailClosedCase(unittest.TestCase):
    """Shared synthetic ISO, previous-install, and staging assertions."""

    def setUp(self) -> None:
        self.temp_dir = Path(tempfile.mkdtemp(prefix="test_prep_fail_closed_"))
        self.dest_root = self.temp_dir / "installed_games"

    def tearDown(self) -> None:
        shutil.rmtree(self.temp_dir, ignore_errors=True)

    def _engine(self, claphanz: bool) -> PreparationEngine:
        registry = _claphanz_registry() if claphanz else TitleRegistry(include_defaults=True)
        return PreparationEngine(base_dir=self.temp_dir, registry=registry)

    def _seed_previous_install(self, disc_id: str) -> tuple[bytes, bytes]:
        target = self.dest_root / disc_id
        target.mkdir(parents=True, exist_ok=True)
        marker = b"synthetic previous install payload"
        (target / "marker.bin").write_bytes(marker)
        manifest_bytes = json.dumps(
            {
                "schema_version": 1,
                "engine_version": "0.2.0",
                "title_id": "previous-install",
                "disc_id": disc_id,
                "iso_path": "",
            },
            indent=2,
        ).encode("utf-8")
        (target / "manifest.json").write_bytes(manifest_bytes)
        return marker, manifest_bytes

    def _assert_previous_install_intact(
        self, disc_id: str, marker: bytes, manifest_bytes: bytes
    ) -> None:
        target = self.dest_root / disc_id
        self.assertEqual((target / "marker.bin").read_bytes(), marker)
        self.assertEqual((target / "manifest.json").read_bytes(), manifest_bytes)
        self.assertEqual(list(self.dest_root.glob(".staging_*")), [])
        self.assertEqual(list(self.dest_root.glob(f"{disc_id}.retired-*")), [])


def _paused_preparation(root: str, destination: str, image: str, checkpoint: str) -> None:
    """Run the production preparer until a real filesystem operation has completed.

    The parent kills this child, or releases it through stdin. No production
    crash hook is needed, and a killed child cannot run exception/finally cleanup.
    """
    root_path, games_root = Path(root), Path(destination)
    target = games_root / RAW_ISO

    def pause(point: str) -> None:
        if point == checkpoint:
            (root_path / "paused").write_text(point, encoding="utf-8")
            sys.stdin.readline()

    real_mkdtemp = tempfile.mkdtemp
    real_rename = Path.rename
    real_rmtree = shutil.rmtree
    real_mkdir = Path.mkdir
    real_link = os.link
    real_dump = json.dump
    real_record = prep_engine._write_build_record
    real_validate = PreparationEngine._validate_staged_outputs

    def mkdtemp(*args, **kwargs):
        result = real_mkdtemp(*args, **kwargs)
        pause("staging-created")
        return result

    def mkdir(path, *args, **kwargs):
        if path.name == "extracted" and path.parent.name.startswith(f".staging_{RAW_ISO}_"):
            pause("iso-pointer-written")
        result = real_mkdir(path, *args, **kwargs)
        if path.parent.name.startswith(f".staging_{RAW_ISO}_"):
            pause(f"{path.name}-created")
        return result

    def link(source, destination, *args, **kwargs):
        if checkpoint == "iso-pointer-written":
            raise OSError("synthetic cross-volume hard-link refusal")
        result = real_link(source, destination, *args, **kwargs)
        pause("iso-linked")
        return result

    def dump(value, stream, *args, **kwargs):
        result = real_dump(value, stream, *args, **kwargs)
        stream.flush()
        pause("manifest-written")
        return result

    def record(*args, **kwargs):
        real_record(*args, **kwargs)
        pause("build-record-written")

    def validate(*args, **kwargs):
        real_validate(*args, **kwargs)
        pause("validated")

    def rename(source, destination):
        destination = Path(destination)
        rollback = checkpoint in ("before-rollback", "after-rollback")
        if source == target:
            kind = "retire"
        elif source.name.startswith(f"{RAW_ISO}.retired-"):
            kind = "rollback" if rollback else "restore"
        elif source.name.startswith(f".staging_{RAW_ISO}_"):
            if rollback:
                raise OSError("synthetic promotion refusal before rollback")
            kind = "promote"
        else:
            return real_rename(source, destination)
        pause(f"before-{kind}")
        result = real_rename(source, destination)
        pause(f"after-{kind}")
        return result

    def rmtree(path, *args, **kwargs):
        path = Path(path)
        kind = "stale-stage" if path.name.startswith(".staging_") else "retired"
        pause(f"before-remove-{kind}")
        if checkpoint == f"during-remove-{kind}":
            # A killed recursive removal may have unlinked only part of a tree.
            # Remove a real child before stopping, so the restart sees that state.
            leaf = next(child for child in path.rglob("*") if child.is_file())
            leaf.unlink()
            pause(checkpoint)
        result = real_rmtree(path, *args, **kwargs)
        pause(f"after-remove-{kind}")
        return result

    with (
        mock.patch.object(tempfile, "mkdtemp", mkdtemp),
        mock.patch.object(Path, "mkdir", mkdir),
        mock.patch.object(Path, "rename", rename),
        mock.patch.object(shutil, "rmtree", rmtree),
        mock.patch.object(os, "link", link),
        mock.patch.object(json, "dump", dump),
        mock.patch.object(prep_engine, "_write_build_record", record),
        mock.patch.object(PreparationEngine, "_validate_staged_outputs", staticmethod(validate)),
    ):
        result = PreparationEngine(base_dir=root_path).prepare_game(
            image, destination_root=games_root
        )
    print(json.dumps({"success": result.success, "error": result.error_message}), flush=True)


def _make_junction(link: Path, target: Path) -> None:
    """Create a Windows directory junction; it needs no privilege, unlike a symbolic link."""
    if sys.platform != "win32":
        raise OSError(errno.ENOSYS, "directory junctions exist only on Windows")
    import _winapi

    _winapi.CreateJunction(str(target), str(link))


class InterruptedPreparationTests(PreparationFailClosedCase):
    """#3778: restarting the production caller recovers every interrupted transition."""

    def setUp(self) -> None:
        super().setUp()
        self.iso_file = self.temp_dir / "raw.iso"
        _create_mock_iso(self.iso_file, disc_id=RAW_ISO)
        self._read_only: list[Path] = []

    def tearDown(self) -> None:
        # A read-only entry would survive the base class's best-effort removal.
        for path in self._read_only:
            with contextlib.suppress(OSError):
                os.chmod(path, stat.S_IWRITE | stat.S_IREAD)
        super().tearDown()

    def _make_read_only(self, path: Path) -> None:
        os.chmod(path, stat.S_IREAD)
        self._read_only.append(path)

    def _assert_image_still_read_only(self, image_bytes: bytes) -> None:
        """The user's image keeps its attribute, its bytes and its own name."""
        self.assertFalse(self.iso_file.stat().st_mode & stat.S_IWRITE)
        self.assertEqual(self.iso_file.read_bytes(), image_bytes)

    def _retired(self) -> list[Path]:
        return sorted(self.dest_root.glob(f"{RAW_ISO}.retired-*"))

    def _assert_new_install_in_place(self) -> None:
        target = self.dest_root / RAW_ISO
        manifest = json.loads((target / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["iso_path"], str(self.iso_file.resolve()))
        self.assertTrue((target / "disc" / "game.iso").samefile(self.iso_file))

    def _start_paused(self, checkpoint: str) -> subprocess.Popen:
        marker = self.temp_dir / "paused"
        marker.unlink(missing_ok=True)
        process = subprocess.Popen(
            [sys.executable, "-c",
             "import sys; sys.path.insert(0, sys.argv[1]); "
             "from test_prep_fail_closed import _paused_preparation; "
             "_paused_preparation(*sys.argv[2:])",
             str(TOOLS_DIR), str(self.temp_dir), str(self.dest_root),
             str(self.iso_file), checkpoint],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True, env={**os.environ, "GIT_NO_LAZY_FETCH": "1"},
        )
        deadline = time.monotonic() + 20
        while not marker.exists() and process.poll() is None and time.monotonic() < deadline:
            time.sleep(0.01)
        if not marker.exists():
            if process.poll() is None:
                process.kill()
            output, errors = process.communicate(timeout=10)
            self.fail(f"{checkpoint} was not reached: {output} {errors}")
        return process

    def _kill_at(self, checkpoint: str) -> None:
        process = self._start_paused(checkpoint)
        process.kill()  # SIGKILL on POSIX; TerminateProcess on Windows.
        process.communicate(timeout=10)
        self.assertNotEqual(process.returncode, 0)

    def _prepare(self, **kwargs) -> PreparationResult:
        return self._engine(claphanz=False).prepare_game(
            self.iso_file, destination_root=self.dest_root, **kwargs
        )

    def _assert_ready_and_clean(self, result: PreparationResult) -> None:
        self.assertTrue(result.success, result.error_message)
        target = self.dest_root / RAW_ISO
        manifest = json.loads((target / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["disc_id"], RAW_ISO)
        self.assertEqual(manifest["iso_path"], str(self.iso_file.resolve()))
        self.assertTrue((target / "disc" / "game.iso").samefile(self.iso_file))
        self.assertTrue((target / "build.json").is_file())
        self.assertEqual(list(self.dest_root.glob(f".staging_{RAW_ISO}_*")), [])
        self.assertEqual(list(self.dest_root.glob(f"{RAW_ISO}.retired-*")), [])

    def test_killed_preparation_restarts_at_every_filesystem_transition(self) -> None:
        checkpoints = (
            "staging-created", "disc-created", "iso-linked", "iso-pointer-written", "extracted-created",
            "manifest-written", "build-record-written", "validated",
            "before-retire", "after-retire", "before-promote", "after-promote",
            "before-rollback", "after-rollback",
            "before-remove-retired", "during-remove-retired", "after-remove-retired",
        )
        for checkpoint in checkpoints:
            with self.subTest(checkpoint=checkpoint):
                shutil.rmtree(self.dest_root, ignore_errors=True)
                marker, _ = self._seed_previous_install(RAW_ISO)
                self._kill_at(checkpoint)
                # Before promotion, the previous bytes remain at target or retiree.
                if checkpoint not in (
                    "after-promote", "before-remove-retired",
                    "during-remove-retired", "after-remove-retired",
                ):
                    copies = list(self.dest_root.glob("*/marker.bin"))
                    self.assertEqual([path.read_bytes() for path in copies], [marker])
                self._assert_ready_and_clean(self._prepare())

    def test_killed_recovery_restarts_before_and_after_each_mutation(self) -> None:
        for checkpoint in (
            "before-restore", "after-restore", "before-remove-stale-stage",
            "during-remove-stale-stage", "after-remove-stale-stage",
        ):
            with self.subTest(checkpoint=checkpoint):
                shutil.rmtree(self.dest_root, ignore_errors=True)
                self._seed_previous_install(RAW_ISO)
                self._kill_at("after-retire")
                self._kill_at(checkpoint)
                self._assert_ready_and_clean(self._prepare())

    def test_failed_restart_restores_previous_install_before_staging(self) -> None:
        marker, manifest_bytes = self._seed_previous_install(RAW_ISO)
        self._kill_at("after-retire")
        retired_name = next(self.dest_root.glob(f"{RAW_ISO}.retired-*")).name
        stale_name = next(self.dest_root.glob(f".staging_{RAW_ISO}_*")).name
        events: list[ProgressEvent] = []
        with mock.patch.object(json, "dump", side_effect=OSError("synthetic restart failure")):
            result = self._prepare(on_progress=events.append)
        self.assertFalse(result.success)
        self.assertTrue((self.dest_root / RAW_ISO / "marker.bin").is_file())
        self._assert_previous_install_intact(RAW_ISO, marker, manifest_bytes)
        messages = "\n".join(event.operation + " " + event.current_item + " " + event.message
                             for event in events)
        self.assertIn(retired_name, messages)
        self.assertIn(stale_name, messages)

    def test_cancelled_restart_keeps_the_restored_install(self) -> None:
        marker, manifest_bytes = self._seed_previous_install(RAW_ISO)
        self._kill_at("after-retire")
        token = prep_engine.CancellationToken()

        def cancel_after_restore(event):
            if event.operation == "Restored interrupted preparation":
                token.cancel()

        result = self._prepare(token=token, on_progress=cancel_after_restore)
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_CANCELLED")
        self._assert_previous_install_intact(RAW_ISO, marker, manifest_bytes)

    def test_killed_first_install_can_restart_without_a_retiree(self) -> None:
        self._kill_at("build-record-written")
        self.assertFalse((self.dest_root / RAW_ISO).exists())
        self.assertEqual(list(self.dest_root.glob(f"{RAW_ISO}.retired-*")), [])
        self._assert_ready_and_clean(self._prepare())

    def test_cleanup_failure_is_reported_after_restoring_the_old_install(self) -> None:
        marker, manifest_bytes = self._seed_previous_install(RAW_ISO)
        self._kill_at("after-retire")
        stale = next(self.dest_root.glob(f".staging_{RAW_ISO}_*"))
        with mock.patch.object(shutil, "rmtree", side_effect=OSError("synthetic cleanup refusal")):
            result = self._prepare()
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
        self.assertIn(stale.name, result.error_message)
        self.assertIn("synthetic cleanup refusal", result.error_message)
        target = self.dest_root / RAW_ISO
        self.assertTrue(target.is_dir())
        self.assertEqual((target / "marker.bin").read_bytes(), marker)
        self.assertEqual((target / "manifest.json").read_bytes(), manifest_bytes)
        self.assertTrue(stale.is_dir())
        self._assert_ready_and_clean(self._prepare())

    def test_installed_title_cleans_multiple_retirees_and_legacy_names(self) -> None:
        self._seed_previous_install(RAW_ISO)
        names = (f"{RAW_ISO}.retired-1", f"{RAW_ISO}.retired-2-89abcdef")
        for name in names:
            folder = self.dest_root / name
            folder.mkdir()
            (folder / f"note-{name}.txt").write_bytes(name.encode())
        events: list[ProgressEvent] = []
        self._assert_ready_and_clean(self._prepare(on_progress=events.append))
        for name in names:  # what was the person's in them is in the install now (#5957)
            note = self.dest_root / RAW_ISO / f"note-{name}.txt"
            self.assertEqual(note.read_bytes(), name.encode())
        removed = [event.current_item for event in events
                   if event.operation == "Removed interrupted preparation folder"]
        for name in names:
            self.assertIn(name, removed)

    def _link_games_root(self, kind: str, link: Path, library: Path) -> None:
        """Make ``link`` name ``library`` as a symbolic link or a Windows junction."""
        if kind == "junction":
            if os.name != "nt":
                self.skipTest("junctions exist only on Windows")
            _make_junction(link, library)
            return
        try:
            link.symlink_to(library, target_is_directory=True)
        except OSError as exc:
            self.skipTest(f"host cannot create a directory symlink: {exc}")

    def test_linked_games_root_installs_and_recovers_in_the_folder_it_names(self) -> None:
        for kind in ("symlink", "junction"):
            with self.subTest(kind=kind):
                library = self.temp_dir / f"library-{kind}"
                library.mkdir()
                (library / "keep.bin").write_bytes(b"library")
                link = self.temp_dir / f"games-{kind}"
                self._link_games_root(kind, link, library)
                engine = self._engine(claphanz=False)

                result = engine.prepare_game(self.iso_file, destination_root=link)
                self.assertTrue(result.success, result.error_message)
                self.assertEqual(result.prepared_root, link / RAW_ISO)
                self.assertTrue((library / RAW_ISO / "manifest.json").is_file())
                self.assertTrue(link.is_symlink() or link.is_junction())

                # An interrupted replacement, as a killed run leaves it, reached through the link.
                retired = library / f"{RAW_ISO}.retired-1-01234567"
                (library / RAW_ISO).rename(retired)
                stale = library / f".staging_{RAW_ISO}_abandoned"
                stale.mkdir()
                (stale / "partial.bin").write_bytes(b"partial")
                with mock.patch.object(json, "dump", side_effect=OSError("synthetic restart failure")):
                    result = engine.prepare_game(self.iso_file, destination_root=link)
                self.assertFalse(result.success)
                self.assertEqual(result.error_message, "synthetic restart failure")
                self.assertTrue((library / RAW_ISO / "manifest.json").is_file())
                self.assertFalse(retired.exists())
                self.assertFalse(stale.exists())

                result = engine.prepare_game(self.iso_file, destination_root=link)
                self.assertTrue(result.success, result.error_message)
                self.assertEqual(
                    sorted(path.name for path in library.iterdir()),
                    sorted([f".promote_{RAW_ISO}.lock", RAW_ISO, "keep.bin"]),
                )
                self.assertEqual((library / "keep.bin").read_bytes(), b"library")

    def test_linked_games_root_spelling_is_returned_unchanged_while_it_reaches_the_install(self) -> None:
        for kind in ("symlink", "junction"):
            with self.subTest(kind=kind):
                library = self.temp_dir / f"library-{kind}"
                library.mkdir()
                link = self.temp_dir / f"games-{kind}"
                self._link_games_root(kind, link, library)
                # The spelling differs from the real folder, so returning the
                # resolved path instead would be visible here.
                self.assertNotEqual(link.resolve(), link)

                result = self._engine(claphanz=False).prepare_game(
                    self.iso_file, destination_root=link
                )
                self.assertTrue(result.success, result.error_message)
                self.assertEqual(str(result.prepared_root), str(link / RAW_ISO))
                self.assertEqual(str(result.manifest_path), str(link / RAW_ISO / "manifest.json"))
                self.assertTrue(result.prepared_root.is_dir())
                self.assertTrue(result.manifest_path.is_file())

    def _prepare_while_the_root_link_is_retargeted(
        self, kind: str, decoy: bool = False, at: str = "staging"
    ) -> None:
        """Point the games link elsewhere ``at`` "staging" (before mkdtemp) or "completion"
        (inside the callback that receives the final progress event)."""
        tag = f"{kind}-{at}-{int(decoy)}"
        library = self.temp_dir / f"library-{tag}"
        elsewhere = self.temp_dir / f"elsewhere-{tag}"
        library.mkdir()
        elsewhere.mkdir()
        if decoy:
            # Where the link now leads, a different folder already has the title's name.
            (elsewhere / RAW_ISO).mkdir()
            (elsewhere / RAW_ISO / "decoy.txt").write_bytes(b"decoy")
        link = self.temp_dir / f"games-{tag}"
        self._link_games_root(kind, link, library)
        real_mkdtemp = tempfile.mkdtemp

        def retarget_then_mkdtemp(*args, **kwargs):
            # The link is pointed somewhere else after recovery, before staging.
            try:
                os.unlink(link)
            except OSError:
                os.rmdir(link)
            self._link_games_root(kind, link, elsewhere)
            return real_mkdtemp(*args, **kwargs)

        completions: list[str] = []

        def retarget_on_completion(event: ProgressEvent) -> None:
            if event.operation == "Preparation complete! Ready to play.":
                completions.append(event.operation)
                retarget_then_mkdtemp()

        engine = self._engine(claphanz=False)
        if at == "completion":
            result = engine.prepare_game(
                self.iso_file, destination_root=link, on_progress=retarget_on_completion
            )
        else:
            with mock.patch.object(tempfile, "mkdtemp", retarget_then_mkdtemp):
                result = engine.prepare_game(self.iso_file, destination_root=link)
        self.assertTrue(result.success, result.error_message)
        if at == "completion":
            self.assertEqual(len(completions), 1)
        if decoy:
            self.assertEqual([path.name for path in elsewhere.iterdir()], [RAW_ISO])
            self.assertEqual(
                [path.name for path in (elsewhere / RAW_ISO).iterdir()], ["decoy.txt"]
            )
        else:
            self.assertEqual(list(elsewhere.iterdir()), [])
        self.assertEqual(
            sorted(path.name for path in library.iterdir()),
            sorted([f".promote_{RAW_ISO}.lock", RAW_ISO]),
        )
        self.assertTrue((library / RAW_ISO / "disc" / "game.iso").samefile(self.iso_file))
        # The link no longer reaches the install, so the reported paths must be
        # the real ones: both exist and are the output just prepared.
        self.assertTrue(result.prepared_root.is_dir())
        self.assertTrue(result.manifest_path.is_file())
        self.assertTrue(result.prepared_root.samefile(library / RAW_ISO))
        self.assertTrue(result.manifest_path.samefile(library / RAW_ISO / "manifest.json"))

    def test_linked_games_root_is_resolved_once_for_the_whole_transaction(self) -> None:
        for kind in ("symlink", "junction"):
            with self.subTest(kind=kind):
                self._prepare_while_the_root_link_is_retargeted(kind)

    def test_retargeted_root_with_a_same_named_folder_still_reports_the_real_install(self) -> None:
        for kind in ("symlink", "junction"):
            with self.subTest(kind=kind):
                self._prepare_while_the_root_link_is_retargeted(kind, decoy=True)

    def test_link_retargeted_by_the_completion_callback_still_reports_the_real_install(self) -> None:
        # The paths are decided after the last callback, so a change made while the
        # application handles the completion event is seen.
        for kind in ("symlink", "junction"):
            for decoy in (False, True):
                with self.subTest(kind=kind, decoy=decoy):
                    self._prepare_while_the_root_link_is_retargeted(
                        kind, decoy=decoy, at="completion"
                    )

    def test_install_lost_during_the_completion_callback_is_a_named_failure_not_a_success(self) -> None:
        def move_folder_away(root: Path) -> None:
            root.rename(root.with_name("moved-away"))

        def remove_manifest(root: Path) -> None:
            (root / "manifest.json").unlink()

        for name, damage in (("folder", move_folder_away), ("manifest", remove_manifest)):
            with self.subTest(lost=name):
                dest = self.temp_dir / f"games-lost-{name}"

                fired: list[str] = []

                def damage_on_completion(
                    event: ProgressEvent, dest: Path = dest, damage=damage, fired: list[str] = fired
                ) -> None:
                    if event.operation == "Preparation complete! Ready to play.":
                        fired.append(event.operation)
                        damage(dest / RAW_ISO)

                result = self._engine(claphanz=False).prepare_game(
                    self.iso_file, destination_root=dest, on_progress=damage_on_completion
                )
                self.assertEqual(len(fired), 1)
                self.assertFalse(result.success)
                self.assertEqual(result.error_code, "PREPARATION_OUTPUT_INVALID")
                self.assertIsNone(result.prepared_root)
                self.assertIsNone(result.manifest_path)

    def test_live_staging_is_busy_and_not_swept(self) -> None:
        marker, manifest_bytes = self._seed_previous_install(RAW_ISO)
        process = self._start_paused("build-record-written")
        try:
            staging = next(self.dest_root.glob(f".staging_{RAW_ISO}_*"))
            before = (staging / "manifest.json").read_bytes()
            result = self._prepare()
            self.assertFalse(result.success)
            self.assertEqual(result.error_code, "PREPARATION_BUSY")
            self.assertEqual((staging / "manifest.json").read_bytes(), before)
            target = self.dest_root / RAW_ISO
            self.assertEqual((target / "marker.bin").read_bytes(), marker)
            self.assertEqual((target / "manifest.json").read_bytes(), manifest_bytes)
            output, errors = process.communicate(input="\n", timeout=20)
            self.assertEqual(process.returncode, 0, errors)
            self.assertTrue(json.loads(output)["success"], output)
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=10)

    def test_multiple_retirees_without_install_are_preserved_and_named(self) -> None:
        self.dest_root.mkdir()
        names = [f"{RAW_ISO}.retired-1-01234567", f"{RAW_ISO}.retired-2-89abcdef",
                 f".staging_{RAW_ISO}_abandoned"]
        for name in names:
            folder = self.dest_root / name
            folder.mkdir()
            (folder / "marker.bin").write_bytes(name.encode())
        result = self._prepare()
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
        for name in names:
            self.assertEqual((self.dest_root / name / "marker.bin").read_bytes(), name.encode())
        for name in names[:2]:
            self.assertIn(name, result.error_message)
        self.assertFalse((self.dest_root / RAW_ISO).exists())

    def test_recovery_rename_failure_preserves_retiree_and_staging(self) -> None:
        self._seed_previous_install(RAW_ISO)
        self._kill_at("after-retire")
        before = sorted(path.name for path in self.dest_root.iterdir())
        real_rename = Path.rename

        def refuse_restore(source, destination):
            if source.name.startswith(f"{RAW_ISO}.retired-"):
                raise OSError("synthetic restore refusal")
            return real_rename(source, destination)

        with mock.patch.object(Path, "rename", refuse_restore):
            result = self._prepare()
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
        self.assertIn("synthetic restore refusal", result.error_message)
        self.assertEqual(sorted(path.name for path in self.dest_root.iterdir()), before)

    def test_cleanup_never_follows_links_or_touches_another_title(self) -> None:
        self._seed_previous_install(RAW_ISO)
        outside = self.temp_dir / "outside"
        outside.mkdir()
        (outside / "keep.bin").write_bytes(b"outside")
        for name in (
            ".staging_TEST000010_keep", "TEST000010.retired-1-01234567",
            f".staging_{RAW_ISO}", "unrelated", f"{RAW_ISO}.retired-not-owned",
        ):
            folder = self.dest_root / name
            folder.mkdir()
            (folder / "keep.bin").write_bytes(b"unrelated")
        other_names = {path.name for path in self.dest_root.iterdir()} - {RAW_ISO}
        stale = self.dest_root / f".staging_{RAW_ISO}_abandoned"
        stale.mkdir()
        try:
            (stale / "outside-link").symlink_to(outside, target_is_directory=True)
        except OSError as exc:
            self.skipTest(f"host cannot create a directory symlink: {exc}")
        result = self._prepare()
        self.assertTrue(result.success, result.error_message)
        self.assertFalse(stale.exists())
        self.assertEqual((outside / "keep.bin").read_bytes(), b"outside")
        for name in other_names:
            self.assertEqual((self.dest_root / name / "keep.bin").read_bytes(), b"unrelated")

    def test_linked_or_non_directory_recovery_entries_are_preserved(self) -> None:
        outside = self.temp_dir / "outside"
        outside.mkdir()
        (outside / "keep.bin").write_bytes(b"outside")
        for entry in (RAW_ISO, f"{RAW_ISO}.retired-1-01234567", f".staging_{RAW_ISO}_abandoned"):
            for kind in ("file", "link", "broken-link"):
                with self.subTest(entry=entry, kind=kind):
                    shutil.rmtree(self.dest_root, ignore_errors=True)
                    self.dest_root.mkdir()
                    path = self.dest_root / entry
                    if kind == "file":
                        path.write_bytes(b"keep")
                    else:
                        try:
                            path.symlink_to(outside if kind == "link" else outside / "missing",
                                            target_is_directory=True)
                        except OSError as exc:
                            self.skipTest(f"host cannot create a directory symlink: {exc}")
                    result = self._prepare()
                    self.assertFalse(result.success)
                    self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
                    self.assertIn(entry, result.error_message)
                    self.assertTrue(path.exists() or path.is_symlink())
                    self.assertEqual((outside / "keep.bin").read_bytes(), b"outside")

    @unittest.skipUnless(os.name == "nt", "junctions exist only on Windows")
    def test_junction_at_a_title_owned_name_is_refused_and_left_where_it_is(self) -> None:
        outside = self.temp_dir / "outside"
        outside.mkdir()
        (outside / "keep.bin").write_bytes(b"outside")
        for entry in (RAW_ISO, f"{RAW_ISO}.retired-1-01234567", f".staging_{RAW_ISO}_abandoned"):
            with self.subTest(entry=entry):
                shutil.rmtree(self.dest_root, ignore_errors=True)
                self.dest_root.mkdir()
                path = self.dest_root / entry
                _make_junction(path, outside)
                result = self._prepare()
                self.assertFalse(result.success)
                self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
                self.assertIn(entry, result.error_message)
                self.assertTrue(path.is_junction())
                self.assertEqual(
                    sorted(child.name for child in self.dest_root.iterdir()),
                    sorted([f".promote_{RAW_ISO}.lock", entry]),
                )
                self.assertEqual([child.name for child in outside.iterdir()], ["keep.bin"])
                self.assertEqual((outside / "keep.bin").read_bytes(), b"outside")

    def test_read_only_source_image_is_prepared_again_and_left_unchanged(self) -> None:
        image_bytes = self.iso_file.read_bytes()
        self._make_read_only(self.iso_file)
        for _ in range(3):
            self._assert_ready_and_clean(self._prepare())
            self._assert_image_still_read_only(image_bytes)

    def test_read_only_source_image_installs_after_a_failed_first_run(self) -> None:
        image_bytes = self.iso_file.read_bytes()
        self._make_read_only(self.iso_file)
        with mock.patch.object(json, "dump", side_effect=OSError("synthetic manifest refusal")):
            result = self._prepare()
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_FAILED")
        self.assertEqual(result.error_message, "synthetic manifest refusal")
        self.assertEqual(list(self.dest_root.glob(".staging_*")), [])
        self._assert_ready_and_clean(self._prepare())
        self._assert_image_still_read_only(image_bytes)

    def test_read_only_source_image_installs_after_a_killed_first_run(self) -> None:
        image_bytes = self.iso_file.read_bytes()
        self._make_read_only(self.iso_file)
        self._kill_at("iso-linked")
        stale = next(self.dest_root.glob(f".staging_{RAW_ISO}_*"))
        self.assertTrue((stale / "disc" / "game.iso").samefile(self.iso_file))
        self._assert_ready_and_clean(self._prepare())
        self._assert_image_still_read_only(image_bytes)

    @unittest.skipUnless(os.name == "nt", "only Windows refuses to delete a read-only name")
    def test_shared_read_only_image_is_never_made_writable_to_finish_a_removal(self) -> None:
        image_bytes = self.iso_file.read_bytes()
        self._make_read_only(self.iso_file)
        self._assert_ready_and_clean(self._prepare())
        unsupported = OSError(errno.EINVAL, "synthetic: no such delete request", None, 87)
        with mock.patch.object(
            prep_engine, "_windows_delete_keeping_attributes", side_effect=unsupported
        ):
            # A removal that keeps failing: first after promotion, then in recovery.
            for attempt in ("after promotion", "in recovery"):
                with self.subTest(attempt=attempt):
                    result = self._prepare()
                    self.assertFalse(result.success)
                    self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
                    (retired,) = self._retired()
                    self.assertIn(retired.name, result.error_message)
                    self.assertIn("read-only", result.error_message)
                    self.assertTrue((retired / "disc" / "game.iso").samefile(self.iso_file))
                    self._assert_image_still_read_only(image_bytes)
                    self._assert_new_install_in_place()
                    self.assertEqual(list(self.dest_root.glob(".staging_*")), [])
        self._assert_ready_and_clean(self._prepare())
        self._assert_image_still_read_only(image_bytes)

    @unittest.skipUnless(os.name == "nt", "only Windows refuses to delete a read-only name")
    def test_failed_run_names_its_staging_folder_when_it_cannot_remove_it(self) -> None:
        image_bytes = self.iso_file.read_bytes()
        self._make_read_only(self.iso_file)
        unsupported = OSError(errno.EINVAL, "synthetic: no such delete request", None, 87)
        events: list[ProgressEvent] = []
        with (
            mock.patch.object(
                prep_engine, "_windows_delete_keeping_attributes", side_effect=unsupported
            ),
            mock.patch.object(json, "dump", side_effect=OSError("synthetic manifest refusal")),
        ):
            result = self._prepare(on_progress=events.append)
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_FAILED")
        (stale,) = self.dest_root.glob(f".staging_{RAW_ISO}_*")
        self.assertTrue(result.error_message.startswith("synthetic manifest refusal"))
        self.assertIn(f"The staging folder {stale.name} could not be removed", result.error_message)
        self.assertIn(stale.name, [event.current_item for event in events
                                   if event.operation == "Staging folder left in place"])
        self.assertEqual(events[-1].stage, prep_engine.PrepStage.FAILED)
        self._assert_image_still_read_only(image_bytes)
        self._assert_ready_and_clean(self._prepare())
        self._assert_image_still_read_only(image_bytes)

    @unittest.skipUnless(os.name == "nt", "only Windows refuses to delete a read-only name")
    def test_read_only_entries_owned_by_a_stale_folder_are_removed(self) -> None:
        unsupported = OSError(errno.EINVAL, "synthetic: no such delete request", None, 87)
        for delete_request in ("supported", "unsupported"):
            with self.subTest(delete_request=delete_request):
                stale = self.dest_root / f".staging_{RAW_ISO}_abandoned"
                (stale / "sub").mkdir(parents=True)
                (stale / "sub" / "own.bin").write_bytes(b"own")
                self._make_read_only(stale / "sub" / "own.bin")
                self._make_read_only(stale / "sub")
                patch = (
                    contextlib.nullcontext() if delete_request == "supported"
                    else mock.patch.object(
                        prep_engine, "_windows_delete_keeping_attributes", side_effect=unsupported
                    )
                )
                with patch:
                    self._assert_ready_and_clean(self._prepare())

    def test_replaced_install_that_cannot_be_removed_is_reported_and_kept_whole(self) -> None:
        marker, manifest_bytes = self._seed_previous_install(RAW_ISO)
        real_rmtree = shutil.rmtree

        def refuse_retired(path, *args, ignore_errors=False, **kwargs):
            # What a persistent refusal looks like to a caller of shutil.rmtree.
            if Path(path).name.startswith(f"{RAW_ISO}.retired-"):
                if ignore_errors:
                    return None
                raise OSError("synthetic removal refusal")
            return real_rmtree(path, *args, ignore_errors=ignore_errors, **kwargs)

        events: list[ProgressEvent] = []
        with mock.patch.object(shutil, "rmtree", refuse_retired):
            for attempt in ("after promotion", "in recovery"):
                with self.subTest(attempt=attempt):
                    events.clear()
                    result = self._prepare(on_progress=events.append)
                    self.assertFalse(result.success)
                    self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
                    (retired,) = self._retired()
                    self.assertIn(f"Could not remove {retired.name}", result.error_message)
                    self.assertIn("synthetic removal refusal", result.error_message)
                    self.assertEqual(
                        "install is in place" in result.error_message, attempt == "after promotion"
                    )
                    self.assertEqual(events[-1].stage, prep_engine.PrepStage.FAILED)
                    # The person's file had moved before the removal was tried (#5957).
                    self.assertEqual(
                        (self.dest_root / RAW_ISO / "marker.bin").read_bytes(), marker)
                    self.assertEqual((retired / "manifest.json").read_bytes(), manifest_bytes)
                    self._assert_new_install_in_place()
                    self.assertEqual(list(self.dest_root.glob(".staging_*")), [])
        self._assert_ready_and_clean(self._prepare())

    def test_failed_promotion_and_failed_rollback_keep_the_previous_install_retired(self) -> None:
        marker, manifest_bytes = self._seed_previous_install(RAW_ISO)
        real_rename = Path.rename

        def refuse_promotion_and_rollback(source, destination):
            if source.name.startswith(f".staging_{RAW_ISO}_"):
                raise OSError("synthetic promotion refusal")
            if source.name.startswith(f"{RAW_ISO}.retired-"):
                raise OSError("synthetic rollback refusal")
            return real_rename(source, destination)

        with mock.patch.object(Path, "rename", refuse_promotion_and_rollback):
            result = self._prepare()
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
        (retired,) = self._retired()
        self.assertIn(retired.name, result.error_message)
        self.assertIn("synthetic promotion refusal", result.error_message)
        self.assertIn("synthetic rollback refusal", result.error_message)
        self.assertEqual((retired / "marker.bin").read_bytes(), marker)
        self.assertEqual((retired / "manifest.json").read_bytes(), manifest_bytes)
        self.assertFalse((self.dest_root / RAW_ISO).exists())
        self.assertEqual(list(self.dest_root.glob(".staging_*")), [])
        # The next run puts it back before it stages anything, even when it then fails.
        with mock.patch.object(json, "dump", side_effect=OSError("synthetic restart failure")):
            self.assertFalse(self._prepare().success)
        self._assert_previous_install_intact(RAW_ISO, marker, manifest_bytes)
        self._assert_ready_and_clean(self._prepare())

    def test_retired_install_is_kept_while_the_title_folder_is_not_a_complete_install(self) -> None:
        # (the title folder has its disc reference, its manifest bytes)
        title_folders: dict[str, tuple[bool, bytes | str | None]] = {
            "empty-manifest-only": (False, b""),
            "no-manifest": (True, None),
            "empty-manifest": (True, b""),
            "manifest-not-utf-8": (True, b"\xff\xfe\x00 not text"),
            "manifest-not-an-object": (True, b"[]"),
            "manifest-of-another-disc": (True, "another-disc"),
        }
        for name, (with_disc_reference, manifest) in title_folders.items():
            with self.subTest(title_folder=name):
                shutil.rmtree(self.dest_root, ignore_errors=True)
                # The retired folder is a real, complete install made by the production route.
                self._assert_ready_and_clean(self._prepare())
                target = self.dest_root / RAW_ISO
                good_manifest = (target / "manifest.json").read_bytes()
                retired = self.dest_root / f"{RAW_ISO}.retired-1765000000-0123abcd"
                target.rename(retired)
                target.mkdir()
                if with_disc_reference:
                    (target / "disc").mkdir()
                    (target / "disc" / "iso_path.txt").write_text(
                        str(self.iso_file.resolve()), encoding="utf-8"
                    )
                manifest_bytes: bytes | None
                if manifest == "another-disc":
                    manifest_bytes = json.dumps(
                        {**json.loads(good_manifest), "disc_id": "TEST00009"}
                    ).encode("utf-8")
                else:
                    assert manifest is None or isinstance(manifest, bytes)
                    manifest_bytes = manifest
                if manifest_bytes is not None:
                    (target / "manifest.json").write_bytes(manifest_bytes)
                # An unreadable or foreign manifest is not this route's: the folder is left
                # alone and named, before anything beside it changes (#5957).
                refused = bool(manifest)
                before = sorted(child.relative_to(target).as_posix() for child in target.rglob("*"))
                events: list[ProgressEvent] = []
                with mock.patch.object(json, "dump", side_effect=OSError("synthetic staging failure")):
                    result = self._prepare(on_progress=events.append)
                self.assertFalse(result.success)
                if refused:
                    self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
                    self.assertIn(str(target.resolve()), result.error_message)
                else:
                    self.assertEqual(result.error_message, "synthetic staging failure")
                self.assertTrue(retired.is_dir(), "the retired install was deleted")
                self.assertEqual((retired / "manifest.json").read_bytes(), good_manifest)
                self.assertTrue((retired / "disc" / "game.iso").samefile(self.iso_file))
                self.assertTrue((retired / "build.json").is_file())
                self.assertEqual(
                    sorted(child.relative_to(target).as_posix() for child in target.rglob("*")),
                    before,
                )
                if refused:
                    target.rename(self.temp_dir / f"moved-aside-{name}")
                    self._assert_ready_and_clean(self._prepare())
                    continue
                kept = [event for event in events if event.operation == "Keeping retired folder"]
                self.assertEqual([event.current_item for event in kept], [retired.name])
                self.assertIn("not a complete install", kept[0].message)
                # Only a complete new install lets the retired folder go.
                self._assert_ready_and_clean(self._prepare())

    def test_stale_retired_folder_is_removed_once_the_title_folder_is_a_complete_install(self) -> None:
        self._assert_ready_and_clean(self._prepare())
        retired = self.dest_root / f"{RAW_ISO}.retired-1765000000-0123abcd"
        retired.mkdir()
        (retired / "marker.bin").write_bytes(b"older install")
        events: list[ProgressEvent] = []
        with mock.patch.object(json, "dump", side_effect=OSError("synthetic staging failure")):
            result = self._prepare(on_progress=events.append)
        self.assertFalse(result.success)
        self.assertEqual(result.error_message, "synthetic staging failure")
        self.assertFalse(retired.exists())
        self.assertIn(retired.name, [event.current_item for event in events
                                     if event.operation == "Removed interrupted preparation folder"])
        self._assert_new_install_in_place()

    def test_title_folder_created_during_promotion_never_costs_the_previous_install(self) -> None:
        marker, manifest_bytes = self._seed_previous_install(RAW_ISO)
        target = self.dest_root / RAW_ISO
        real_rename = Path.rename

        def other_program_then_rename(source, destination):
            if source.name.startswith(f".staging_{RAW_ISO}_"):
                target.mkdir()
                (target / "other.bin").write_bytes(b"other program")
            return real_rename(source, destination)

        with mock.patch.object(Path, "rename", other_program_then_rename):
            result = self._prepare()
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
        (retired,) = self._retired()
        self.assertIn(f"kept in {retired.name}", result.error_message)
        self.assertEqual((target / "other.bin").read_bytes(), b"other program")
        self.assertEqual(list(self.dest_root.glob(".staging_*")), [])
        # A later run that fails while staging must not delete it either.
        with mock.patch.object(json, "dump", side_effect=OSError("synthetic staging failure")):
            self.assertFalse(self._prepare().success)
        self.assertEqual((retired / "marker.bin").read_bytes(), marker)
        self.assertEqual((retired / "manifest.json").read_bytes(), manifest_bytes)
        self.assertEqual((target / "other.bin").read_bytes(), b"other program")
        # Nor does one that would succeed replace the other program's folder (#5957).
        refused = self._prepare()
        self.assertFalse(refused.success)
        self.assertIn(str(target.resolve()), refused.error_message)
        self.assertEqual((target / "other.bin").read_bytes(), b"other program")
        target.rename(self.temp_dir / "moved-aside")
        self._assert_ready_and_clean(self._prepare())
        self.assertEqual((target / "marker.bin").read_bytes(), marker)

    def test_previous_install_is_kept_when_the_promoted_folder_fails_the_output_check(self) -> None:
        marker, manifest_bytes = self._seed_previous_install(RAW_ISO)
        target = self.dest_root / RAW_ISO
        real_rename = Path.rename

        def promote_then_lose_the_manifest(source, destination):
            result = real_rename(source, destination)
            if source.name.startswith(f".staging_{RAW_ISO}_"):
                # As after power loss: the manifest write was never made durable.
                (target / "manifest.json").write_bytes(b"")
            return result

        with mock.patch.object(Path, "rename", promote_then_lose_the_manifest):
            result = self._prepare()
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
        (retired,) = self._retired()
        self.assertIn(retired.name, result.error_message)
        self.assertIn("Nothing was removed", result.error_message)
        self.assertEqual((retired / "marker.bin").read_bytes(), marker)
        self.assertEqual((retired / "manifest.json").read_bytes(), manifest_bytes)
        self._assert_ready_and_clean(self._prepare())

    def _tree(self, root: Path) -> dict[str, bytes | None]:
        return {path.relative_to(root).as_posix(): path.read_bytes() if path.is_file() else None
                for path in root.rglob("*") if not path.name.startswith(".promote_")}

    def test_saves_and_notes_in_the_games_folder_stay(self) -> None:
        """#5957: preparing a game again deleted what the person had in its folder."""
        self._assert_ready_and_clean(self._prepare())
        target = self.dest_root / RAW_ISO
        mine = {
            "memstick/PSP/SAVEDATA/TEST00001DATA00/DATA.BIN": b"synthetic save",
            "notes.txt": b"my note",
            "disc/label.txt": b"beside the image",
            "extracted/sub/mine.bin": b"in the data folder",
        }
        for name, data in mine.items():
            (target / name).parent.mkdir(parents=True, exist_ok=True)
            (target / name).write_bytes(data)
        (target / "empty").mkdir()
        # A run that fails leaves them, a run killed at any step does not cost them, and a
        # run that ends well has them in the new install.
        with mock.patch.object(json, "dump", side_effect=OSError("synthetic staging failure")):
            self.assertFalse(self._prepare().success)
        for checkpoint in (None, "after-retire", "after-promote", "before-remove-retired",
                           "during-remove-retired"):
            with self.subTest(checkpoint=checkpoint):
                if checkpoint is not None:
                    self._kill_at(checkpoint)
                self._assert_ready_and_clean(self._prepare())
                for name, data in mine.items():
                    self.assertEqual((target / name).read_bytes(), data, name)
                self.assertTrue((target / "empty").is_dir())

    def test_a_folder_prepare_did_not_make_is_left_and_named(self) -> None:
        """#5957: a folder with no manifest, or one for another disc, is not replaced."""
        target = self.dest_root / RAW_ISO
        manifests = {
            "none": None,
            "another-disc": {"disc_id": "TEST00009", "engine_version": "0.3.0"},
            "another-tool": {"disc_id": RAW_ISO},
        }
        for name, manifest in manifests.items():
            with self.subTest(manifest=name):
                shutil.rmtree(self.dest_root, ignore_errors=True)
                target.mkdir(parents=True)
                (target / "notes.txt").write_bytes(b"my note")
                if manifest is not None:
                    (target / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
                before = self._tree(self.dest_root)
                result = self._prepare()
                self.assertFalse(result.success)
                self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
                self.assertIn(str(target.resolve()), result.error_message)
                self.assertEqual(self._tree(self.dest_root), before)

    def test_a_file_of_mine_at_a_name_prepare_writes_stops_it(self) -> None:
        """#5957: the last copy of a disc image, and records prepare did not write."""
        target = self.dest_root / RAW_ISO
        for name in ("disc/game.iso", "build.json"):
            with self.subTest(name=name):
                shutil.rmtree(self.dest_root, ignore_errors=True)
                self._assert_ready_and_clean(self._prepare())
                (target / name).unlink()
                (target / name).write_bytes(b"mine")
                before = self._tree(self.dest_root)
                result = self._prepare()
                self.assertFalse(result.success)
                self.assertIn(name, result.error_message)
                self.assertEqual(self._tree(self.dest_root), before)
        # The image to prepare is itself in the folder: it must not move under the run.
        shutil.rmtree(self.dest_root, ignore_errors=True)
        self._assert_ready_and_clean(self._prepare())
        inside = target / "my-image.iso"
        shutil.copyfile(self.iso_file, inside)
        result = self._engine(claphanz=False).prepare_game(
            inside, destination_root=self.dest_root)
        self.assertFalse(result.success)
        self.assertIn("my-image.iso", result.error_message)
        self.assertTrue(inside.is_file())

    def test_two_folders_with_the_same_save_are_both_kept(self) -> None:
        """#5957: an older folder whose saves can't move is kept whole and named."""
        self._assert_ready_and_clean(self._prepare())
        target = self.dest_root / RAW_ISO
        retired = self.dest_root / f"{RAW_ISO}.retired-1765000000-0123abcd"
        for folder in (target, retired):
            (folder / "memstick").mkdir(parents=True)
            (folder / "memstick" / "save.bin").write_bytes(folder.name.encode())
        (retired / "notes.txt").write_bytes(b"older note")
        result = self._prepare()
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
        self.assertIn(str(retired.resolve()), result.error_message)
        self.assertIn("memstick", result.error_message)
        for folder in (target, retired):
            self.assertEqual((folder / "memstick" / "save.bin").read_bytes(), folder.name.encode())
        self.assertTrue((retired / "notes.txt").is_file(), "nothing moves unless everything can")

    def test_a_note_in_both_folders_is_never_replaced_by_the_older_one(self) -> None:
        """#5957: a rename replaces a plain file without a word where it refuses a folder."""
        self._assert_ready_and_clean(self._prepare())
        target = self.dest_root / RAW_ISO
        retired = self.dest_root / f"{RAW_ISO}.retired-1765000000-0123abcd"
        retired.mkdir()
        (retired / "notes.txt").write_bytes(b"older note")
        (target / "notes.txt").write_bytes(b"current note")
        result = self._prepare()
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
        self.assertIn("notes.txt", result.error_message)
        self.assertEqual((target / "notes.txt").read_bytes(), b"current note")
        self.assertEqual((retired / "notes.txt").read_bytes(), b"older note")

    def test_the_new_install_gets_the_current_save_not_an_older_one(self) -> None:
        """#5957: an incomplete install beside a retired one, a save in each."""
        self._assert_ready_and_clean(self._prepare())
        target = self.dest_root / RAW_ISO
        retired = self.dest_root / f"{RAW_ISO}.retired-1765000000-0123abcd"
        shutil.rmtree(target / "disc")  # the install is prepare's own, and not complete
        for folder, save in ((target, b"current save"), (retired, b"older save")):
            (folder / "memstick").mkdir(parents=True)
            (folder / "memstick" / "save.bin").write_bytes(save)
        result = self._prepare()
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
        self.assertIn(str(retired.resolve()), result.error_message)
        self._assert_new_install_in_place()
        self.assertEqual((target / "memstick" / "save.bin").read_bytes(), b"current save")
        self.assertEqual((retired / "memstick" / "save.bin").read_bytes(), b"older save")

    def test_a_restored_folder_prepare_did_not_make_is_not_replaced(self) -> None:
        """#5957: the folder is put back at the game's name, then left alone and named."""
        target = self.dest_root / RAW_ISO
        retired = self.dest_root / f"{RAW_ISO}.retired-1765000000-0123abcd"
        retired.mkdir(parents=True)
        (retired / "notes.txt").write_bytes(b"my note")
        result = self._prepare()
        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_RECOVERY_REQUIRED")
        self.assertIn(str(target.resolve()), result.error_message)
        self.assertEqual(self._tree(self.dest_root),
                         {RAW_ISO: None, f"{RAW_ISO}/notes.txt": b"my note"})

    def test_a_disc_image_put_back_with_the_same_bytes_does_not_stop_prepare(self) -> None:
        """#5957: the old link is then the last of its file, but the image itself is not lost."""
        self._assert_ready_and_clean(self._prepare())
        image = self.iso_file.read_bytes()
        self.iso_file.unlink()
        self.iso_file.write_bytes(image)
        self._assert_ready_and_clean(self._prepare())
        # One changed byte of the same length, with the same time: that image is the last copy.
        times = self.iso_file.stat()
        self.iso_file.unlink()
        self.iso_file.write_bytes(image[:-1] + bytes([image[-1] ^ 1]))
        os.utime(self.iso_file, ns=(times.st_atime_ns, times.st_mtime_ns))
        result = self._prepare()
        self.assertFalse(result.success)
        self.assertIn("disc/game.iso", result.error_message)
        self.assertEqual((self.dest_root / RAW_ISO / "disc" / "game.iso").read_bytes(), image)

    def test_ordinary_replacement_is_not_reported_as_an_interrupted_preparation(self) -> None:
        self._assert_ready_and_clean(self._prepare())
        events: list[ProgressEvent] = []
        self._assert_ready_and_clean(self._prepare(on_progress=events.append))
        operations = [event.operation for event in events]
        self.assertNotIn("interrupted", " ".join(operations).lower())
        self.assertIn("Removed replaced install folder", operations)
        stages = [event.stage for event in events]
        first_ready = stages.index(prep_engine.PrepStage.READY)
        self.assertEqual(set(stages[first_ready:]), {prep_engine.PrepStage.READY})


class RouteBlockedTests(PreparationFailClosedCase):
    """A claphanz_xb profile whose archive stage cannot run is never READY."""

    def test_zero_xb_preparation_is_not_promoted_as_ready(self) -> None:
        """Failing-before: the no-XB synthetic ISO used to become a success.

        On origin/main a claphanz_xb profile staged only the ISO hardlink,
        found zero ``*.xb*`` candidates, swallowed any parser failure, wrote a
        manifest, promoted the tree, emitted READY, and returned
        ``success=True``.
        """
        iso_file = self.temp_dir / "claphanz.iso"
        _create_mock_iso(iso_file, disc_id=CLAPHANZ_ISO)

        events: list[ProgressEvent] = []
        result = self._engine(claphanz=True).prepare_game(
            iso_file,
            on_progress=events.append,
            destination_root=self.dest_root,
        )

        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_ROUTE_UNSUPPORTED")
        self.assertEqual(result.disc_id, CLAPHANZ_ISO)
        self.assertIsNone(result.prepared_root)
        self.assertIsNone(result.manifest_path)

        stages = [event.stage.value for event in events]
        self.assertNotIn("READY", stages)
        self.assertIn("FAILED", stages)

        self.assertFalse(self.dest_root.exists())

    def test_blocked_route_leaves_previous_install_untouched(self) -> None:
        marker, manifest_bytes = self._seed_previous_install(CLAPHANZ_ISO)
        iso_file = self.temp_dir / "claphanz.iso"
        _create_mock_iso(iso_file, disc_id=CLAPHANZ_ISO)

        result = self._engine(claphanz=True).prepare_game(
            iso_file,
            destination_root=self.dest_root,
        )

        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_ROUTE_UNSUPPORTED")
        self._assert_previous_install_intact(CLAPHANZ_ISO, marker, manifest_bytes)

    def test_hostile_xb_iso_fixtures_fail_closed_and_preserve_previous_install(
        self,
    ) -> None:
        """The Python route gate refuses before reading any appended XB payload."""
        for variant, payload in _hostile_xb_payloads().items():
            with self.subTest(variant=variant):
                case_dir = self.temp_dir / variant
                case_dir.mkdir()
                dest_root = case_dir / "installed_games"
                target = dest_root / CLAPHANZ_ISO
                target.mkdir(parents=True)
                marker = f"previous install for {variant}".encode("utf-8")
                (target / "marker.bin").write_bytes(marker)
                manifest_bytes = json.dumps(
                    {"schema_version": 1, "disc_id": CLAPHANZ_ISO}
                ).encode("utf-8")
                (target / "manifest.json").write_bytes(manifest_bytes)

                iso_file = case_dir / "hostile.iso"
                _iso_with_payload(iso_file, payload, CLAPHANZ_ISO)

                events: list[ProgressEvent] = []
                result = PreparationEngine(
                    base_dir=case_dir, registry=_claphanz_registry()
                ).prepare_game(
                    iso_file,
                    on_progress=events.append,
                    destination_root=dest_root,
                )

                self.assertFalse(result.success)
                self.assertEqual(result.error_code, "PREPARATION_ROUTE_UNSUPPORTED")
                self.assertNotIn(
                    "READY", [event.stage.value for event in events]
                )
                self.assertEqual((target / "marker.bin").read_bytes(), marker)
                self.assertEqual(
                    (target / "manifest.json").read_bytes(), manifest_bytes
                )
                self.assertEqual(list(dest_root.glob(".staging_*")), [])
                self.assertEqual(
                    list(dest_root.glob(f"{CLAPHANZ_ISO}.retired-*")), []
                )

    def test_xb_probe_import_failure_cannot_become_success(self) -> None:
        """Preparation does not import xb_probe, and an unimportable xb_probe cannot become success."""
        saved_modules = {
            name: mod
            for name, mod in list(sys.modules.items())
            if name == "xb_probe" or name.startswith("xb_probe.")
        }
        for name in saved_modules:
            sys.modules.pop(name, None)
        blocker = _ImportBlocker("xb_probe")
        sys.meta_path.insert(0, blocker)
        try:
            with self.assertRaises(ImportError):
                __import__("xb_probe")
            self.assertEqual(blocker.attempts, ["xb_probe"])
            blocker.attempts.clear()

            claphanz_iso = self.temp_dir / "claphanz.iso"
            _create_mock_iso(claphanz_iso, disc_id=CLAPHANZ_ISO)
            blocked = self._engine(claphanz=True).prepare_game(
                claphanz_iso,
                destination_root=self.dest_root,
            )

            raw_iso = self.temp_dir / "raw.iso"
            _create_mock_iso(raw_iso, disc_id=RAW_ISO)
            raw = self._engine(claphanz=False).prepare_game(
                raw_iso,
                destination_root=self.dest_root,
            )
            self.assertEqual(blocker.attempts, [])
        finally:
            sys.meta_path.remove(blocker)
            sys.modules.update(saved_modules)

        self.assertFalse(blocked.success)
        self.assertEqual(blocked.error_code, "PREPARATION_ROUTE_UNSUPPORTED")
        self.assertTrue(raw.success)
        self.assertTrue(raw.prepared_root.is_dir())


class _RecordingStager:
    """Stands in for the player's staging transaction and records each call."""

    def __init__(self, result: PreparationResult, progress: tuple[int, ...] = ()) -> None:
        self.result = result
        self.progress = progress
        self.calls: list[tuple[Path, str]] = []

    def __call__(self, iso: Path, disc_id: str, progress) -> PreparationResult:
        self.calls.append((iso, disc_id))
        for percent in self.progress:
            progress(percent, f"{percent}/100")
        return self.result


class NativeStagingRouteTests(PreparationFailClosedCase):
    """An archive disc is handed to the native staging transaction, never to Python."""

    def _native_engine(self, stager) -> PreparationEngine:
        return PreparationEngine(
            base_dir=self.temp_dir, registry=_claphanz_registry(), native_stager=stager
        )

    def test_archive_disc_is_staged_by_the_native_transaction(self) -> None:
        """Failing-before: the route refused every archive disc it was given."""
        iso_file = self.temp_dir / "claphanz.iso"
        _create_mock_iso(iso_file, disc_id=CLAPHANZ_ISO)
        prepared = self.temp_dir / "user" / "games" / CLAPHANZ_ISO
        stager = _RecordingStager(
            PreparationResult(success=True, disc_id=CLAPHANZ_ISO, prepared_root=prepared),
            progress=(25, 100),
        )

        events: list[ProgressEvent] = []
        result = self._native_engine(stager).prepare_game(iso_file, on_progress=events.append)

        self.assertTrue(result.success, result.error_message)
        self.assertEqual(result.prepared_root, prepared)
        self.assertIsNone(result.manifest_path)
        self.assertEqual(stager.calls, [(iso_file.resolve(), CLAPHANZ_ISO)])
        stages = [event.stage.value for event in events]
        self.assertIn("EXTRACTING_ARCHIVES", stages)
        self.assertEqual(stages[-1], "READY")
        self.assertEqual(
            [event.completed for event in events if event.current_item], [25, 100]
        )
        self.assertFalse(
            any(event.cancellable for event in events if event.stage.value == "EXTRACTING_ARCHIVES")
        )
        # Python wrote nothing of its own: no games folder, no staging tree.
        self.assertFalse((self.temp_dir / "games").exists())

    def test_native_failure_is_reported_with_its_boundary_and_never_ready(self) -> None:
        iso_file = self.temp_dir / "claphanz.iso"
        _create_mock_iso(iso_file, disc_id=CLAPHANZ_ISO)
        message = "[STAGE_DATA_FOLDER_MISSING] This disc image has no 'xbdata' folder."
        stager = _RecordingStager(PreparationResult(
            success=False, disc_id=CLAPHANZ_ISO,
            error_code="STAGE_DATA_FOLDER_MISSING", error_message=message,
        ))

        events: list[ProgressEvent] = []
        result = self._native_engine(stager).prepare_game(iso_file, on_progress=events.append)

        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "STAGE_DATA_FOLDER_MISSING")
        self.assertEqual(result.error_message, message)
        stages = [event.stage.value for event in events]
        self.assertNotIn("READY", stages)
        self.assertEqual(stages[-1], "FAILED")

    def test_destination_is_refused_for_archive_discs(self) -> None:
        """--dest cannot move archive staging out of the per-user data root."""
        iso_file = self.temp_dir / "claphanz.iso"
        _create_mock_iso(iso_file, disc_id=CLAPHANZ_ISO)
        stager = _RecordingStager(PreparationResult(success=True, disc_id=CLAPHANZ_ISO))

        result = self._native_engine(stager).prepare_game(
            iso_file, destination_root=self.dest_root
        )

        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_DESTINATION_UNSUPPORTED")
        self.assertIn("--user-data-root", result.error_message)
        self.assertEqual(stager.calls, [])
        self.assertFalse(self.dest_root.exists())

    def test_missing_player_is_named_with_the_next_step(self) -> None:
        iso_file = self.temp_dir / "claphanz.iso"
        _create_mock_iso(iso_file, disc_id=CLAPHANZ_ISO)
        user_root = self.temp_dir / "user"
        missing = self.temp_dir / "no-player-here" / PLAYER_EXECUTABLE
        stager = NativeTitleStager(user_root, player=missing)

        result = self._native_engine(stager).prepare_game(iso_file)

        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PLAYER_NOT_FOUND")
        self.assertIn(str(missing), result.error_message)
        self.assertIn("--player", result.error_message)
        self.assertFalse(user_root.exists())

    def test_release_layout_player_is_found_beside_the_source_folder(self) -> None:
        source_root = self.temp_dir / "release" / "source"
        stager = NativeTitleStager(self.temp_dir / "user", source_root=source_root)
        self.assertEqual(
            stager.candidates(),
            [source_root / "build" / PLAYER_EXECUTABLE,
             self.temp_dir / "release" / "bin" / PLAYER_EXECUTABLE],
        )

    def test_concurrent_native_preparations_do_not_collide_on_build_record(self) -> None:
        """Two native preparations of one title never write build.json at once (#3646).\n\n        The per-title lock makes the second one busy while the first replaces the\n        record; the writer still gives every call its own temporary name.\n        """
        iso_file = self.temp_dir / "claphanz.iso"
        _create_mock_iso(iso_file, disc_id=CLAPHANZ_ISO)
        prepared = self.temp_dir / "user" / "games" / CLAPHANZ_ISO
        prepared.mkdir(parents=True)

        def stage(iso: Path, disc_id: str, progress) -> PreparationResult:
            del iso, progress
            return PreparationResult(success=True, disc_id=disc_id, prepared_root=prepared)

        engine = self._native_engine(stage)
        real_replace = os.replace
        build_target = prepared / prep_engine.BUILD_RECORD_NAME
        interleaved = False
        second_results: list[PreparationResult] = []
        seen_temps: list[Path] = []

        def interleaving_replace(src, dst) -> None:
            nonlocal interleaved
            dst_path = Path(dst)
            if dst_path == build_target:
                seen_temps.append(Path(src))
                if not interleaved:
                    interleaved = True
                    second_results.append(engine.prepare_game(iso_file))
            real_replace(src, dst)

        with mock.patch.object(prep_engine.os, "replace", side_effect=interleaving_replace):
            first_result = engine.prepare_game(iso_file)

        self.assertTrue(interleaved)
        self.assertEqual(len(second_results), 1)
        self.assertFalse(second_results[0].success)
        self.assertEqual(second_results[0].error_code, "PREPARATION_BUSY")
        self.assertTrue(first_result.success, first_result.error_message)
        self.assertEqual(len(seen_temps), 1)
        self.assertEqual(seen_temps[0].parent, prepared)
        record = json.loads(build_target.read_text(encoding="utf-8"))
        self.assertEqual(record, first_result.build)
        self.assertEqual(list(prepared.glob("build.json*.tmp")), [])

        # A failed replace removes its temporary file and never emits READY.
        failure_events: list[ProgressEvent] = []
        with mock.patch.object(
            prep_engine.os, "replace", side_effect=OSError("synthetic replace failure")
        ):
            failed_result = engine.prepare_game(iso_file, on_progress=failure_events.append)

        self.assertFalse(failed_result.success)
        self.assertEqual(failed_result.error_code, "PREPARATION_FAILED")
        self.assertNotIn("READY", [event.stage.value for event in failure_events])
        self.assertEqual(failure_events[-1].stage.value, "FAILED")
        self.assertEqual(list(prepared.glob("build.json*.tmp")), [])


    def test_build_record_temporaries_are_unique_per_write(self) -> None:
        """Two overlapping writers of one directory never share a temporary (#3646)."""
        real_replace = os.replace
        seen: list[Path] = []
        nested = False

        def nesting_replace(src, dst) -> None:
            nonlocal nested
            seen.append(Path(src))
            if not nested:
                nested = True
                prep_engine._write_build_record(self.temp_dir, {"status": "inner"})
            real_replace(src, dst)

        with mock.patch.object(prep_engine.os, "replace", nesting_replace):
            prep_engine._write_build_record(self.temp_dir, {"status": "outer"})

        self.assertEqual(len(seen), 2)
        self.assertNotEqual(seen[0], seen[1])
        self.assertEqual(list(self.temp_dir.glob("build.json.*.tmp")), [])
    def test_busy_title_lock_blocks_build_record_write_in_native_route(self) -> None:
        """A held per-title lock makes the native route busy, not failed (#3646)."""
        iso_file = self.temp_dir / "claphanz.iso"
        _create_mock_iso(iso_file, disc_id=CLAPHANZ_ISO)
        games_root = self.temp_dir / "games"
        prepared = games_root / CLAPHANZ_ISO

        def make_stager() -> _RecordingStager:
            prepared.mkdir(parents=True, exist_ok=True)
            return _RecordingStager(
                PreparationResult(success=True, disc_id=CLAPHANZ_ISO, prepared_root=prepared)
            )

        games_root.mkdir(parents=True)
        holder = subprocess.Popen(
            [
                sys.executable,
                "-c",
                "import sys, pathlib;"
                "sys.path.insert(0, sys.argv[1]);"
                "from nk_core.prep_engine import _promotion_lock;"
                "cm = _promotion_lock(pathlib.Path(sys.argv[2]), sys.argv[3]);"
                "cm.__enter__();"
                "print('locked', flush=True);"
                "sys.stdin.readline()",
                str(Path(__file__).resolve().parent),
                str(games_root),
                CLAPHANZ_ISO,
            ],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
        )
        try:
            assert holder.stdout is not None
            self.assertEqual(holder.stdout.readline().strip(), "locked")
            events: list[ProgressEvent] = []
            busy = self._native_engine(make_stager()).prepare_game(
                iso_file, on_progress=events.append
            )

            self.assertFalse(busy.success)
            self.assertEqual(busy.error_code, "PREPARATION_BUSY")
            self.assertTrue(busy.error_message.endswith("Try again when it finishes."))
            self.assertEqual(events[-1].stage.value, "FAILED")
            self.assertEqual(list(prepared.glob("build.json*")), [])
            self.assertEqual(list(games_root.glob(".staging_*")), [])

            assert holder.stdin is not None
            holder.stdin.write("\n")
            holder.stdin.flush()
            holder.wait(timeout=30)

            done = self._native_engine(make_stager()).prepare_game(iso_file)
            self.assertTrue(done.success, done.error_message)
            self.assertTrue((prepared / "build.json").is_file())
            self.assertEqual(list(prepared.glob("build.json.*.tmp")), [])
        finally:
            if holder.poll() is None:
                holder.kill()
            holder.wait(timeout=30)
            for stream in (holder.stdin, holder.stdout):
                if stream is not None:
                    stream.close()

    def test_build_record_is_synced_before_it_replaces_the_target(self) -> None:
        calls: list[tuple[str, str]] = []
        real_fsync = os.fsync
        real_replace = os.replace

        def recording_fsync(fd: int) -> None:
            calls.append(("fsync", ""))
            real_fsync(fd)

        def recording_replace(source, destination) -> None:
            calls.append(("replace", Path(source).name))
            real_replace(source, destination)

        with mock.patch.object(prep_engine.os, "fsync", recording_fsync), mock.patch.object(
            prep_engine.os, "replace", recording_replace
        ):
            prep_engine._write_build_record(self.temp_dir, {"status": "untracked"})

        self.assertEqual([name for name, _ in calls], ["fsync", "replace"])
        self.assertTrue(calls[1][1].startswith("build.json."))
        self.assertTrue((self.temp_dir / "build.json").is_file())

class PrepPreflightSideEffectTests(PreparationFailClosedCase):
    """Compatibility selection must never write beside the ISO."""

    def test_prepare_without_destination_does_not_write_beside_iso(self) -> None:
        from test_iso_parity import (
            build_psp_container,
            create_test_iso_with_executables,
        )

        source_dir = self.temp_dir / "source"
        source_dir.mkdir()
        iso_file = source_dir / "encrypted.iso"
        create_test_iso_with_executables(
            iso_file, build_psp_container(), disc_id=RAW_ISO
        )
        # Preparation decrypts nothing: a key file beside the ISO and the old
        # override pointing at it are both ignored, and nothing is written.
        synthetic_key = source_dir / "keys" / "psp-keyfile.json"
        synthetic_key.parent.mkdir()
        synthetic_key.write_text("synthetic test marker", encoding="utf-8")
        source_names = {path.name for path in source_dir.iterdir()}

        with mock.patch.dict(os.environ, {"NAKAGAWA_PSP_KEY_FILE": str(synthetic_key)}):
            result = self._engine(claphanz=False).prepare_game(
                iso_file, destination_root=None
            )

        self.assertTrue(result.success, result.error_message)
        self.assertEqual({path.name for path in source_dir.iterdir()}, source_names)
        # Re-parsed: MSYS2's Python joins iterdir() children with a backslash under a forward-slash parent.
        self.assertEqual([Path(os.fspath(path)) for path in synthetic_key.parent.iterdir()], [synthetic_key])
        self.assertEqual(synthetic_key.read_text(encoding="utf-8"), "synthetic test marker")
        manifest = json.loads(result.manifest_path.read_text(encoding="utf-8"))
        self.assertEqual(manifest["boot_executable"], "EBOOT.BIN")


class TransactionHardeningTests(PreparationFailClosedCase):
    """Required outputs are validated before promotion; failures preserve the install."""

    def test_unattributable_manifest_is_not_promoted(self) -> None:
        """Failing-before: a manifest for the wrong disc used to be promoted.

        The validation gate must reject a staged manifest that is not
        attributable to the disc and profile actually prepared; origin/main
        wrote the manifest straight through to a successful promotion.
        """
        marker, manifest_bytes = self._seed_previous_install(RAW_ISO)
        iso_file = self.temp_dir / "raw.iso"
        _create_mock_iso(iso_file, disc_id=RAW_ISO)

        real_dump = json.dump

        def corrupt_manifest(obj, fp, **kwargs):
            obj = dict(obj)
            obj["disc_id"] = "TEST90002"
            real_dump(obj, fp, **kwargs)

        with mock.patch(
            "nk_core.prep_engine.json.dump", side_effect=corrupt_manifest
        ):
            result = self._engine(claphanz=False).prepare_game(
                iso_file,
                destination_root=self.dest_root,
            )

        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_OUTPUT_INVALID")
        self._assert_previous_install_intact(RAW_ISO, marker, manifest_bytes)

    def test_early_refusals_end_progress_with_failed_event(self) -> None:
        profile = TitleProfile(
            id="synthetic-qualified-title",
            name="Synthetic Qualified Title",
            disc_ids=[RAW_ISO],
            regions=["TEST"],
            save_namespace=RAW_ISO,
        )
        cases = (
            (
                "boundary",
                mock.DEFAULT,
                prep_engine.IsoInspectionError(
                    "synthetic PBP refusal", boundary_code="PBP_HEADER_TRUNCATED"
                ),
            ),
            (
                "unqualified",
                IsoMetadata(
                    disc_id=RAW_ISO,
                    title="Synthetic Title",
                    matched_profile=profile,
                    qualification_error="synthetic revision refusal",
                ),
                None,
            ),
            (
                "unsupported",
                IsoMetadata(disc_id=UNSUPPORTED_ISO, title="Synthetic Unsupported Title"),
                None,
            ),
        )
        for label, metadata, error in cases:
            with self.subTest(route=label):
                iso_file = self.temp_dir / f"{label}.iso"
                _create_mock_iso(iso_file, disc_id=RAW_ISO)
                events: list[ProgressEvent] = []
                registry = TitleRegistry(include_defaults=False)
                registry.register(profile)
                engine = PreparationEngine(base_dir=self.temp_dir, registry=registry)
                if error is not None:
                    inspector = mock.patch.object(
                        prep_engine, "inspect_iso", side_effect=error
                    )
                else:
                    inspector = mock.patch.object(
                        prep_engine, "inspect_iso", return_value=metadata
                    )
                with inspector:
                    result = engine.prepare_game(iso_file, on_progress=events.append)

                self.assertFalse(result.success)
                self.assertTrue(events)
                self.assertEqual(events[-1].stage.value, "FAILED")

    def test_manifest_write_failure_fails_and_preserves_previous_install(
        self,
    ) -> None:
        marker, manifest_bytes = self._seed_previous_install(RAW_ISO)
        iso_file = self.temp_dir / "raw.iso"
        _create_mock_iso(iso_file, disc_id=RAW_ISO)

        with mock.patch(
            "nk_core.prep_engine.json.dump",
            side_effect=OSError("synthetic disk-full write failure"),
        ):
            result = self._engine(claphanz=False).prepare_game(
                iso_file,
                destination_root=self.dest_root,
            )

        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_FAILED")
        self.assertIn("synthetic disk-full write failure", result.error_message)
        self._assert_previous_install_intact(RAW_ISO, marker, manifest_bytes)

    def test_promotion_rename_failure_restores_previous_install(self) -> None:
        marker, manifest_bytes = self._seed_previous_install(RAW_ISO)
        iso_file = self.temp_dir / "raw.iso"
        _create_mock_iso(iso_file, disc_id=RAW_ISO)

        original_rename = Path.rename

        def fail_staging_promotion(self, target):
            if self.name.startswith(".staging_"):
                raise OSError("synthetic promotion failure")
            return original_rename(self, target)

        with mock.patch.object(Path, "rename", fail_staging_promotion):
            result = self._engine(claphanz=False).prepare_game(
                iso_file,
                destination_root=self.dest_root,
            )

        self.assertFalse(result.success)
        self.assertEqual(result.error_code, "PREPARATION_FAILED")
        self._assert_previous_install_intact(RAW_ISO, marker, manifest_bytes)

    def test_concurrent_promotions_do_not_interleave_or_orphan_retired_install(self) -> None:
        """Two preparations of one title must not interleave retire-and-promote (#3645)."""
        self._seed_previous_install(RAW_ISO)
        iso_file = self.temp_dir / "raw.iso"
        _create_mock_iso(iso_file, disc_id=RAW_ISO)
        engine = self._engine(claphanz=False)

        original_rename = Path.rename
        target_dir = self.dest_root / RAW_ISO
        interleaved = False
        second_results: list[PreparationResult] = []
        second_events: list[ProgressEvent] = []

        def interleaving_rename(path_self: Path, target: Path) -> Path:
            nonlocal interleaved
            moved = original_rename(path_self, target)
            if (
                not interleaved
                and path_self == target_dir
                and ".retired-" in Path(target).name
            ):
                interleaved = True
                second_results.append(
                    engine.prepare_game(
                        iso_file,
                        on_progress=second_events.append,
                        destination_root=self.dest_root,
                    )
                )
            return moved

        with mock.patch.object(Path, "rename", interleaving_rename):
            first_result = engine.prepare_game(
                iso_file,
                destination_root=self.dest_root,
            )

        self.assertTrue(interleaved)
        self.assertEqual(len(second_results), 1)
        self.assertTrue(first_result.success, first_result.error_message)
        self.assertFalse(second_results[0].success)
        self.assertEqual(second_results[0].error_code, "PREPARATION_BUSY")
        self.assertNotIn("READY", [event.stage.value for event in second_events])
        self.assertEqual(second_events[-1].stage.value, "FAILED")

        manifest = json.loads((target_dir / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["disc_id"], RAW_ISO)
        self.assertEqual(manifest["iso_path"], str(iso_file.resolve()))
        self.assertTrue((target_dir / "marker.bin").is_file(), "the person's file is kept")
        self.assertEqual(list(self.dest_root.glob(".staging_*")), [])
        self.assertEqual(list(self.dest_root.glob(f"{RAW_ISO}.retired-*")), [])
        lock_file = self.dest_root / f".promote_{RAW_ISO}.lock"
        self.assertTrue(lock_file.is_file())

        # After the first promotion finishes, its OS lock is released so the
        # retained lock file does not block a subsequent run.
        third_result = engine.prepare_game(iso_file, destination_root=self.dest_root)
        self.assertTrue(third_result.success, third_result.error_message)
        self.assertEqual(list(self.dest_root.glob(f"{RAW_ISO}.retired-*")), [])
        self.assertTrue(lock_file.is_file())

    def test_lock_is_held_through_staging_to_target_rename(self) -> None:
        """A second preparation started inside the final rename is busy (#3645)."""
        self._seed_previous_install(RAW_ISO)
        iso_file = self.temp_dir / "raw.iso"
        _create_mock_iso(iso_file, disc_id=RAW_ISO)
        engine = self._engine(claphanz=False)

        original_rename = Path.rename
        target_dir = self.dest_root / RAW_ISO
        second_results: list[PreparationResult] = []

        def interleaving_rename(path_self: Path, target: Path) -> Path:
            if (
                not second_results
                and path_self.name.startswith(".staging_")
                and Path(target) == target_dir
            ):
                second_results.append(
                    engine.prepare_game(iso_file, destination_root=self.dest_root)
                )
            return original_rename(path_self, target)

        with mock.patch.object(Path, "rename", interleaving_rename):
            first_result = engine.prepare_game(iso_file, destination_root=self.dest_root)

        self.assertEqual(len(second_results), 1)
        self.assertTrue(first_result.success, first_result.error_message)
        self.assertFalse(second_results[0].success)
        self.assertEqual(second_results[0].error_code, "PREPARATION_BUSY")
        self.assertEqual(list(self.dest_root.glob(".staging_*")), [])
        self.assertEqual(list(self.dest_root.glob(f"{RAW_ISO}.retired-*")), [])
        self.assertTrue((target_dir / "marker.bin").is_file(), "the person's file is kept")

    def test_leftover_unlocked_promotion_lock_file_does_not_block_preparation(self) -> None:
        """A leftover .promote_<disc_id>.lock file from a crashed run must not block (#3645)."""
        self.dest_root.mkdir(parents=True, exist_ok=True)
        stale_lock = self.dest_root / f".promote_{RAW_ISO}.lock"
        stale_lock.write_bytes(b"\0")

        iso_file = self.temp_dir / "raw.iso"
        _create_mock_iso(iso_file, disc_id=RAW_ISO)

        result = self._engine(claphanz=False).prepare_game(
            iso_file,
            destination_root=self.dest_root,
        )

        self.assertTrue(result.success, result.error_message)
        self.assertEqual(result.disc_id, RAW_ISO)
        self.assertIsNotNone(result.prepared_root)
        self.assertTrue(stale_lock.is_file())
        self.assertEqual(list(self.dest_root.glob(".staging_*")), [])
        self.assertEqual(list(self.dest_root.glob(f"{RAW_ISO}.retired-*")), [])

    def test_cso_preparation_uses_the_expanded_iso_for_identity_and_staging(self) -> None:
        from test_disc_expand import build_cso
        from test_iso_parity import create_test_iso_with_executables

        executable = b"synthetic EBOOT executable for compressed preparation"
        plain_iso = self.temp_dir / "synthetic-raw.iso"
        create_test_iso_with_executables(
            plain_iso, executable, disc_id=RAW_ISO, title="Synthetic Raw Preparation"
        )
        compressed_iso = self.temp_dir / "synthetic-raw.cso"
        compressed_iso.write_bytes(build_cso(plain_iso.read_bytes()))
        executable_sha256 = hashlib.sha256(executable).hexdigest()
        profile = TitleProfile(
            id="synthetic-compressed-raw-v1",
            name="Synthetic Compressed Raw",
            disc_ids=[RAW_ISO],
            regions=["TEST"],
            archive_format="raw",
            save_namespace=RAW_ISO,
            builds=[{
                "executable_sha256": executable_sha256,
                "status": "supported",
                "label": "synthetic supported build",
            }],
        )
        registry = TitleRegistry(include_defaults=False)
        registry.register(profile)

        result = PreparationEngine(base_dir=self.temp_dir, registry=registry).prepare_game(
            compressed_iso, destination_root=self.dest_root
        )

        self.assertTrue(result.success, result.error_message)
        self.assertIsNotNone(result.prepared_root)
        self.assertEqual(result.build["status"], "supported")
        assert result.prepared_root is not None
        manifest = json.loads((result.prepared_root / "manifest.json").read_text(encoding="utf-8"))
        prepared_iso = Path(manifest["iso_path"])
        self.assertNotEqual(prepared_iso, compressed_iso)
        self.assertEqual(prepared_iso.read_bytes(), plain_iso.read_bytes())
        self.assertEqual(manifest["iso_size"], prepared_iso.stat().st_size)
        self.assertEqual((result.prepared_root / "disc" / "game.iso").read_bytes(),
                         plain_iso.read_bytes())

    def test_raw_preparation_completes_with_verified_required_outputs(
        self,
    ) -> None:
        """The supported route still succeeds, with outputs beyond the manifest."""
        iso_file = self.temp_dir / "raw.iso"
        _create_mock_iso(iso_file, disc_id=RAW_ISO)

        events: list[ProgressEvent] = []
        result = self._engine(claphanz=False).prepare_game(
            iso_file,
            on_progress=events.append,
            destination_root=self.dest_root,
        )

        self.assertTrue(result.success)
        self.assertIsNotNone(result.prepared_root)
        assert result.prepared_root is not None
        self.assertEqual(result.prepared_root.name, RAW_ISO)

        disc_dir = result.prepared_root / "disc"
        self.assertTrue(disc_dir.is_dir())
        game_iso = disc_dir / "game.iso"
        iso_pointer = disc_dir / "iso_path.txt"
        self.assertTrue(game_iso.exists() or iso_pointer.is_file())
        if iso_pointer.is_file():
            self.assertEqual(
                Path(iso_pointer.read_text(encoding="utf-8").strip()), iso_file
            )

        self.assertIsNotNone(result.manifest_path)
        manifest = json.loads(result.manifest_path.read_text(encoding="utf-8"))
        self.assertEqual(manifest["disc_id"], RAW_ISO)
        self.assertEqual(manifest["title_id"], "synthetic-allegrex-v1")
        self.assertEqual(manifest["archive_format"], "raw")
        self.assertEqual(manifest["iso_path"], str(iso_file))
        self.assertEqual(manifest["iso_size"], iso_file.stat().st_size)

        self.assertIn("READY", [event.stage.value for event in events])
        self.assertEqual(list(self.dest_root.glob(".staging_*")), [])


class CliFailClosedTests(PreparationFailClosedCase):
    """``python tools/nk_cli.py prepare ...`` fails closed under the real invocation."""

    def _run_cli(self, *args: str, env_extra: dict[str, str] | None = None):
        env = dict(os.environ)
        # The CLI reads the per-user data root (its title manifests) on every
        # prepare; keep that inside this test's scratch folder.
        profile = self.temp_dir / "profile"
        env.update({
            "LOCALAPPDATA": str(profile / "localappdata"),
            "APPDATA": str(profile / "appdata"),
            "USERPROFILE": str(profile),
            "HOME": str(profile),
            "XDG_DATA_HOME": str(profile / "data"),
            "XDG_CONFIG_HOME": str(profile / "config"),
            "XDG_CACHE_HOME": str(profile / "cache"),
        })
        if env_extra:
            env.update(env_extra)
        return subprocess.run(
            [sys.executable, str(TOOLS_DIR / "nk_cli.py"), *args],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
            cwd=str(self.temp_dir),
            timeout=120,
        )

    def test_cli_prepare_succeeds_for_raw_profile(self) -> None:
        iso_file = self.temp_dir / "raw.iso"
        _create_mock_iso(iso_file, disc_id=RAW_ISO)

        proc = self._run_cli(
            "prepare", str(iso_file), "--dest", str(self.dest_root)
        )

        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("Preparation successful", proc.stdout)

        target = self.dest_root / RAW_ISO
        manifest = json.loads((target / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["disc_id"], RAW_ISO)
        self.assertEqual(manifest["archive_format"], "raw")
        self.assertTrue(
            (target / "disc" / "game.iso").exists()
            or (target / "disc" / "iso_path.txt").is_file()
        )
        self.assertEqual(list(self.dest_root.glob(".staging_*")), [])

    def test_cli_prepare_fails_closed_for_unsupported_disc(self) -> None:
        iso_file = self.temp_dir / "unsupported.iso"
        _create_mock_iso(iso_file, disc_id=UNSUPPORTED_ISO)

        proc = self._run_cli(
            "prepare", str(iso_file), "--dest", str(self.dest_root)
        )

        self.assertEqual(proc.returncode, 1)
        self.assertIn("ISO_UNSUPPORTED_TITLE", proc.stderr)
        self.assertFalse((self.dest_root / UNSUPPORTED_ISO).exists())

    def test_cli_prepare_fails_closed_for_malformed_iso(self) -> None:
        iso_file = self.temp_dir / "malformed.iso"
        iso_file.write_bytes(b"not an iso")

        proc = self._run_cli(
            "prepare", str(iso_file), "--dest", str(self.dest_root)
        )

        self.assertEqual(proc.returncode, 1)
        self.assertIn("Preparation failed", proc.stderr)
        self.assertFalse(self.dest_root.exists())

    def _claphanz_pythonpath(self) -> str:
        """Seed a claphanz_xb profile into the CLI's default registry.

        The default registry holds no XB profile, so it is added through
        ``sitecustomize`` on ``PYTHONPATH``; the command under test remains a
        literal ``python tools/nk_cli.py prepare ...``.
        """
        site_dir = self.temp_dir / "sitecustom"
        site_dir.mkdir()
        (site_dir / "sitecustomize.py").write_text(
            "import sys\n"
            f"sys.path.insert(0, {str(TOOLS_DIR)!r})\n"
            "import nk_core.title_registry as _tr\n"
            "from nk_core import TitleProfile, TitleRegistry\n"
            "_reg = TitleRegistry(include_defaults=True)\n"
            "_reg.register(TitleProfile(\n"
            "    id='claphanz-synthetic-v1',\n"
            "    name='ClapHanz Synthetic',\n"
            f"    disc_ids=['{CLAPHANZ_ISO}'],\n"
            "    regions=['TEST'],\n"
            "    archive_format='claphanz_xb',\n"
            "    archive_relpath='UMD_DATA/xbdata',\n"
            f"    save_namespace='{CLAPHANZ_ISO}',\n"
            "))\n"
            "_tr._DEFAULT_REGISTRY = _reg\n",
            encoding="utf-8",
        )
        existing_pythonpath = os.environ.get("PYTHONPATH")
        pythonpath = str(site_dir)
        if existing_pythonpath:
            pythonpath = pythonpath + os.pathsep + existing_pythonpath
        return pythonpath

    def test_cli_prepare_never_reports_success_for_claphanz_profile(self) -> None:
        """--dest cannot send an archive disc's files outside the data folder."""
        iso_file = self.temp_dir / "claphanz.iso"
        _create_mock_iso(iso_file, disc_id=CLAPHANZ_ISO)

        proc = self._run_cli(
            "prepare",
            str(iso_file),
            "--dest",
            str(self.dest_root),
            env_extra={"PYTHONPATH": self._claphanz_pythonpath()},
        )

        self.assertEqual(proc.returncode, 1, proc.stdout)
        self.assertIn("PREPARATION_DESTINATION_UNSUPPORTED", proc.stderr)
        self.assertNotIn("Preparation successful", proc.stdout)
        self.assertFalse((self.dest_root / CLAPHANZ_ISO).exists())
        self.assertEqual(list(self.dest_root.glob(".staging_*")), [])

    def test_cli_prepare_names_a_missing_player_calmly(self) -> None:
        iso_file = self.temp_dir / "claphanz.iso"
        _create_mock_iso(iso_file, disc_id=CLAPHANZ_ISO)
        user_root = self.temp_dir / "user-data"
        missing = self.temp_dir / "missing" / PLAYER_EXECUTABLE

        proc = self._run_cli(
            "prepare", str(iso_file), "--user-data-root", str(user_root),
            "--player", str(missing),
            env_extra={"PYTHONPATH": self._claphanz_pythonpath()},
        )

        self.assertEqual(proc.returncode, 1, proc.stdout)
        self.assertIn("PLAYER_NOT_FOUND", proc.stderr)
        self.assertIn("--player", proc.stderr)
        self.assertNotIn("Traceback", proc.stderr)
        self.assertFalse((user_root / "games").exists())

    def test_cli_prepare_stages_an_archive_disc_through_the_player(self) -> None:
        """The literal CLI command sets up an archive disc and Play can find it.

        Failing-before: the command refused every archive disc
        (PREPARATION_ROUTE_UNSUPPORTED). It now runs the player's staging
        transaction: the archive is extracted, promoted into the per-user data
        root, and recorded in the library; a second run reuses the files and
        clears what an interrupted run left behind.
        """
        if not BUILT_PLAYER.is_file():
            self.skipTest(
                f"{BUILT_PLAYER} is not built; run `mingw32-make player` (`make player` "
                "on Linux) to exercise the native staging route"
            )
        from test_iso_parity import (
            archive_title_manifest,
            build_plain_mips_elf,
            create_archive_title_iso,
        )

        disc_id = "ULUS99996"
        iso_file = self.temp_dir / "archive.iso"
        create_archive_title_iso(iso_file, disc_id=disc_id, title="Synthetic Archive",
                                 executable=build_plain_mips_elf())
        user_root = self.temp_dir / "user-data"
        (user_root / "manifests").mkdir(parents=True)
        (user_root / "manifests" / "archive.json").write_text(
            json.dumps(archive_title_manifest(disc_id, "archive-ulus99996")),
            encoding="utf-8",
        )

        proc = self._run_cli("prepare", str(iso_file), "--user-data-root", str(user_root))

        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("Preparation successful", proc.stdout)
        self.assertIn(f"build-package {disc_id}", proc.stdout)
        game_root = user_root / "games" / disc_id
        member = game_root / "xbdata" / "menu" / "assets.xb.d" / "data" / "raw.bin"
        self.assertEqual(member.read_bytes(), b"synthetic archive member")
        library = json.loads((user_root / "library.json").read_text(encoding="utf-8"))
        [game] = library["games"]
        self.assertEqual(game["disc_id"], disc_id)
        self.assertTrue(game["assets_staged"])
        self.assertEqual(Path(game["prepared_root"]).resolve(), game_root.resolve())
        self.assertEqual(game["extracted_asset_count"], 2)

        # An interrupted earlier run left an unpromoted staging tree behind.
        leftover = user_root / "games" / f".staging_{disc_id}"
        leftover.mkdir()
        (leftover / "partial.bin").write_bytes(b"partial")
        again = self._run_cli("prepare", str(iso_file), "--user-data-root", str(user_root))

        self.assertEqual(again.returncode, 0, again.stdout + again.stderr)
        self.assertIn("already in place", again.stdout)
        self.assertFalse(leftover.exists())
        self.assertEqual(member.read_bytes(), b"synthetic archive member")


if __name__ == "__main__":
    unittest.main()
